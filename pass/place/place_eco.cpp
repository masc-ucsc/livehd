// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "place_internal.hpp"

// Incremental (ECO) placement: wished edits spread and legalized into a placed frame, and local re-placement.
namespace livehd::placement {
namespace {
// Dynamic incident-net extrema avoid rescanning a high-fanout net for every
// dirty sink. Own pins are removed during a cell's search and reinserted only
// after its chosen site; pending cells therefore retain their original seeds.
class Eco_connectivity {
  struct Net {
    double weight = 1;
    std::multiset<double> x, y;
  };
  struct Pin_point {
    size_t net = 0;
    double x = 0, y = 0;
    std::array<Point, 2> offsets;
  };
  struct Term {
    double weight = 1;
    std::array<ph::Rect, 2> origins;
  };
  std::vector<Net> nets;
  std::vector<Pin_point> pins;
  std::vector<std::vector<size_t>> incident;
  std::vector<Term> terms;
  std::array<std::pair<double, double>, 2> minima;
  double strength;
  static double outside(double value, double lo, double hi) { return std::max({lo - value, 0.0, value - hi}); }

public:
  Eco_connectivity(const View& v, const ph::Technology& tech, const std::vector<size_t>& edits, double weight) : incident(v.cells.size()), strength(weight) {
    std::vector<bool> dirty(v.cells.size());
    for (const auto i : edits) {
      dirty[i] = true;
    }
    const auto& d = v.design;
    for (size_t n = 0; n < d.net_weights.size(); ++n) {
      if (!d.net_mask.empty() && !d.net_mask[n]) {
        continue;  // pre-CTS clocks and empty nets are absent from HPWL
      }
      const auto begin = d.flat_net2pin_start[n], end = d.flat_net2pin_start[n + 1];
      bool relevant = false;
      for (int k = begin; k < end; ++k) {
        const auto node = d.pin2node[d.flat_net2pin[k]];
        relevant |= node < static_cast<int>(dirty.size()) && dirty[node];
      }
      if (!relevant) {
        continue;
      }
      const auto net = nets.size();
      nets.emplace_back();
      nets.back().weight = d.net_weights[n];
      for (int k = begin; k < end; ++k) {
        const auto p = d.flat_net2pin[k], node = d.pin2node[p];
        const double x = d.node_x[node] + d.pin_offset_x[p], y = d.node_y[node] + d.pin_offset_y[p];
        nets.back().x.insert(x);
        nets.back().y.insert(y);
        if (node < static_cast<int>(dirty.size()) && dirty[node]) {
          const auto& cell = v.cells[node];
          const auto& macro = tech.macros.at(cell.macro);
          incident[node].push_back(pins.size());
          pins.push_back({
              net,
              x,
              y,
              {placement_pin_offset(macro, v.pins[p].pin, Orientation::N, tech.dbu), placement_pin_offset(macro, v.pins[p].pin, Orientation::FS, tech.dbu)}
          });
        }
      }
    }
  }
  size_t net_count() const { return nets.size(); }
  size_t pin_count() const { return pins.size(); }
  bool active() const { return !terms.empty(); }
  void prepare(size_t cell, double seed_x) {
    terms.clear();
    // incident[cell] is grouped by net, since construction visits whole nets.
    for (size_t first = 0; first < incident[cell].size();) {
      const auto net = pins[incident[cell][first]].net;
      auto& other = nets[net];
      std::array<ph::Rect, 2> own;
      for (auto& box : own) {
        box = {std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(),
               -std::numeric_limits<double>::infinity()};
      }
      size_t last = first;
      while (last < incident[cell].size() && pins[incident[cell][last]].net == net) {
        const auto& pin = pins[incident[cell][last++]];
        other.x.erase(other.x.find(pin.x));
        other.y.erase(other.y.find(pin.y));
        for (size_t o = 0; o < own.size(); ++o) {
          const auto [x, y] = pin.offsets[o];
          own[o].xl = std::min(own[o].xl, x);
          own[o].xh = std::max(own[o].xh, x);
          own[o].yl = std::min(own[o].yl, y);
          own[o].yh = std::max(own[o].yh, y);
        }
      }
      if (!other.x.empty()) {
        Term term;
        term.weight = strength * other.weight;
        for (size_t o = 0; o < own.size(); ++o) {
          const double xa = *other.x.begin() - own[o].xl, xb = *other.x.rbegin() - own[o].xh;
          const double ya = *other.y.begin() - own[o].yl, yb = *other.y.rbegin() - own[o].yh;
          term.origins[o] = {std::min(xa, xb), std::min(ya, yb), std::max(xa, xb), std::max(ya, yb)};
        }
        terms.push_back(term);
      }
      first = last;
    }
    for (size_t o = 0; o < minima.size(); ++o) {
      std::vector<std::pair<double, double>> points{
          {seed_x, 1}
      };
      double total = 1;
      for (const auto& term : terms) {
        points.emplace_back(term.origins[o].xl, term.weight / 2);
        points.emplace_back(term.origins[o].xh, term.weight / 2);
        total += term.weight;
      }
      std::sort(points.begin(), points.end());
      double cumulative = 0;
      for (size_t k = 0; k < points.size(); ++k) {
        cumulative += points[k].second;
        if (cumulative >= total / 2) {
          minima[o] = {points[k].first, cumulative == total / 2 && k + 1 < points.size() ? points[k + 1].first : points[k].first};
          break;
        }
      }
    }
  }
  double preferred_x(double seed_x, bool fs) const { return std::clamp(seed_x, minima[fs].first, minima[fs].second); }
  double vertical(double y, bool fs) const {
    double result = 0;
    for (const auto& term : terms) {
      const auto& box = term.origins[fs];
      result += term.weight * outside(y, box.yl, box.yh);
    }
    return result;
  }
  double horizontal(double x, bool fs) const {
    double result = 0;
    for (const auto& term : terms) {
      const auto& box = term.origins[fs];
      result += term.weight * outside(x, box.xl, box.xh);
    }
    return result;
  }
  void commit(size_t cell, const Ann_place& chosen) {
    const bool fs = chosen.orientation == Orientation::FS;
    for (const auto id : incident[cell]) {
      auto& pin = pins[id];
      pin.x = chosen.x + pin.offsets[fs].first;
      pin.y = chosen.y + pin.offsets[fs].second;
      nets[pin.net].x.insert(pin.x);
      nets[pin.net].y.insert(pin.y);
    }
  }
};
}  // namespace
namespace place_impl {
// An ECO re-places a cell that is new to the reference or whose master or
// footprint changed.
bool eco_dirty(const std::map<std::string, const ph::Component*>& reference, const Cell& c) {
  const auto it = reference.find(c.name);
  return it == reference.end() || it->second->macro != c.macro || it->second->place.width != c.place.width || it->second->place.height != c.place.height;
}
// Wished positions of the cells an optimization step added or moved. Nothing legalizes them, so a step that seeds
// many cells at one spot (the buffers of one net, the repairs of one cone) leaves a pile several times denser than
// the rows hold, and the router would have to carry it out. A pile is spread here the way global placement would
// have: a cell in a bin that is over the target density takes the nearest position of a bin with room. That goes for the
// new cells. One of the `reference` placement, resized or with other nets, stays unless the bin cannot hold its cells: it is
// where global placement wants it, and often critical.
void spread_wished_edits(View& v, const ph::Technology& tech, const ph::Floorplan& reference, const std::vector<std::string>& changed, double density) {
  if (changed.empty() || v.fp.rows.empty() || density <= 0) {
    return;
  }
  const auto& first = v.fp.rows.front();
  const int64_t rh = std::llround(tech.sites.at(first.site).height * tech.dbu);
  const int64_t bin = std::max<int64_t>(8 * rh, 1);
  const int64_t x0 = first.x, y0 = first.y;
  // The last bin of a row or column takes what is left. A sliver of its own would be full with one cell.
  const int64_t nx = std::max<int64_t>(1, first.count * first.step / bin);
  const int64_t ny = std::max<int64_t>(1, (v.fp.rows.back().y + rh - y0) / bin);
  const auto end_x = [&](int64_t bx) { return bx + 1 < nx ? x0 + (bx + 1) * bin : x0 + first.count * first.step; };
  const auto end_y = [&](int64_t by) { return by + 1 < ny ? y0 + (by + 1) * bin : v.fp.rows.back().y + rh; };
  const auto at
      = [&](int64_t x, int64_t y) { return std::pair{std::clamp<int64_t>((x - x0) / bin, 0, nx - 1), std::clamp<int64_t>((y - y0) / bin, 0, ny - 1)}; };
  std::vector<double> fill(size_t(nx * ny), 0.0), cap(size_t(nx * ny), 0.0);
  for (const auto& r : v.fp.rows) {
    const int64_t by = std::clamp<int64_t>((r.y - y0) / bin, 0, ny - 1);
    for (int64_t b = 0; b < nx; ++b) {
      const int64_t lo = std::max<int64_t>(r.x, x0 + b * bin), hi = std::min<int64_t>(r.x + r.count * r.step, end_x(b));
      cap[size_t(by * nx + b)] += double(std::max<int64_t>(0, hi - lo)) * double(rh);
    }
  }
  const std::set<std::string> edited(changed.begin(), changed.end());
  std::unordered_set<std::string_view> placed;
  placed.reserve(reference.components.size());
  for (const auto& c : reference.components) {
    placed.insert(c.name.view());
  }
  std::vector<size_t> move;
  for (size_t i = 0; i < v.cells.size(); ++i) {
    const auto& c = v.cells[i];
    if (!c.place.is_valid() || !tech.macros.at(c.macro).klass.starts_with("CORE")) {
      continue;
    }
    const auto [bx, by] = at(c.place.x + c.place.width / 2, c.place.y + c.place.height / 2);
    fill[size_t(by * nx + bx)] += double(c.place.width) * double(c.place.height);
    if (edited.contains(c.name) && !c.locked && c.place.status != Status::FIXED && c.place.status != Status::LOCKED) {
      move.push_back(i);
    }
  }
  const auto stays = std::ranges::stable_partition(move, [&](size_t i) { return !placed.contains(v.cells[i].name); }).begin();
  size_t moved = 0;
  // An edit seeded outside the rows (a buffer for a port at the die edge) is brought to the nearest row first.
  for (size_t i : move) {
    auto& c = v.cells[i];
    const int64_t xmax = std::max<int64_t>(x0, x0 + first.count * first.step - c.place.width), ymax = v.fp.rows.back().y;
    c.place.x = std::clamp<int64_t>(c.place.x, x0, xmax);
    c.place.y = std::clamp<int64_t>(c.place.y, y0, ymax);
  }
  for (auto it = move.begin(); it != move.end(); ++it) {
    auto& c = v.cells[*it];
    const auto area = double(c.place.width) * double(c.place.height);
    const auto [bx, by] = at(c.place.x + c.place.width / 2, c.place.y + c.place.height / 2);
    const double limit = it < stays ? density : std::max(density, 1.);
    if (fill[size_t(by * nx + bx)] <= cap[size_t(by * nx + bx)] * limit) {
      continue;
    }
    int64_t pick_x = -1, pick_y = -1;
    for (int64_t ring = 1; ring < std::max(nx, ny) && pick_x < 0; ++ring) {
      double best = std::numeric_limits<double>::infinity();
      for (int64_t dy = -ring; dy <= ring; ++dy) {
        for (int64_t dx = -ring; dx <= ring; ++dx) {
          if (std::max(std::abs(dx), std::abs(dy)) != ring || bx + dx < 0 || bx + dx >= nx || by + dy < 0 || by + dy >= ny) {
            continue;
          }
          const size_t k = size_t((by + dy) * nx + bx + dx);
          if (cap[k] > 0 && fill[k] + area <= cap[k] * limit && fill[k] / cap[k] < best) {
            best = fill[k] / cap[k];
            pick_x = bx + dx;
            pick_y = by + dy;
          }
        }
      }
    }
    if (pick_x < 0) {
      continue;
    }
    fill[size_t(by * nx + bx)] -= area;
    fill[size_t(pick_y * nx + pick_x)] += area;
    const int64_t xmax = std::max<int64_t>(x0, x0 + first.count * first.step - c.place.width), ymax = v.fp.rows.back().y;
    c.place.x = std::clamp<int64_t>(std::clamp<int64_t>(c.place.x, x0 + pick_x * bin, std::max(x0 + pick_x * bin, end_x(pick_x) - c.place.width)), x0, xmax);
    c.place.y = std::clamp<int64_t>(std::clamp<int64_t>(c.place.y, y0 + pick_y * bin, std::max(y0 + pick_y * bin, end_y(pick_y) - c.place.height)), y0, ymax);
    ++moved;
  }
  if (moved) {
    std::fprintf(stderr, "wished edits: %zu of %zu spread out of bins above density %.2f\n", moved, move.size(), density);
  }
}

// Nearest-whitespace ECO legalization of the dirty single-row CORE cells
// around every other cell. Multi-row obstacles keep multirow_padding_sites
// free on both sides.
bool legalize_edits(View& v, const ph::Technology& tech, const ph::Floorplan& reference, const std::vector<std::string>& forced, Eco_stats& stats,
                    const std::vector<std::string>& trace_cells, double connectivity_weight, unsigned multirow_padding_sites) {
  const auto connectivity_start = std::chrono::steady_clock::now();
  const std::set<std::string> traced(trace_cells.begin(), trace_cells.end());
  std::vector<Eco_trace> trace;
  const auto original = v.cells;
  std::map<std::string, const ph::Component*> old;
  for (const auto& c : reference.components) {
    old.emplace(c.name, &c);
  }
  std::set<std::string> dirty(forced.begin(), forced.end());
  for (const auto& c : v.cells) {
    if (eco_dirty(old, c)) {
      dirty.insert(c.name);
    }
  }
  const auto& first = v.fp.rows.front();
  const int64_t sw = first.step, rh = std::llround(tech.sites.at(first.site).height * tech.dbu);
  std::vector<Ann_place> obstacles;
  std::vector<size_t> edits;
  for (size_t i = 0; i < v.cells.size(); ++i) {
    const auto& c = v.cells[i];
    const auto mask = ph::placement_mask({c.name, c.macro, c.place}, tech);
    if (mask == ph::Placement_mask::soft) {
      continue;
    }
    if (!dirty.contains(c.name) || c.locked || c.place.status == Status::FIXED || c.place.status == Status::LOCKED) {
      auto obstacle = c.place;
      if (mask == ph::Placement_mask::none && !tech.macros.at(c.macro).klass.starts_with("CORE")) {
        obstacle.x -= v.halo_x;
        obstacle.y -= v.halo_y;
        obstacle.width += 2 * v.halo_x;
        obstacle.height += 2 * v.halo_y;
      } else if (multirow_padding_sites && is_multirow_core(tech, tech.macros.at(c.macro), v.fp)) {
        const auto padded = padded_rect(tech, {c.name, c.macro, c.place}, multirow_padding_sites);
        obstacle.x = std::llround(padded.xl);
        obstacle.width = std::llround(padded.xh - padded.xl);
      }
      obstacles.push_back(obstacle);
    } else if (!tech.macros.at(c.macro).klass.starts_with("CORE") || c.place.height != rh) {
      return false;
    } else {
      edits.push_back(i);
    }
  }
  std::sort(edits.begin(), edits.end(), [&](size_t a, size_t b) {
    return v.cells[a].place.width != v.cells[b].place.width ? v.cells[a].place.width > v.cells[b].place.width : v.cells[a].name < v.cells[b].name;
  });
  std::unique_ptr<Eco_connectivity> connectivity;
  if (connectivity_weight > 0) {
    connectivity = std::make_unique<Eco_connectivity>(v, tech, edits, connectivity_weight);
  }
  size_t candidate_sites = 0, candidate_rows = 0;
  // Preserve the exhaustive row/gap search, but collect each row's obstacles
  // once. Scanning every cell for every row of every inserted buffer is costly
  // even when a large core has abundant whitespace.
  std::vector<std::vector<std::pair<int64_t, int64_t>>> occupied_rows(v.fp.rows.size());
  const auto add_obstacle = [&](const Ann_place& p, bool sorted) {
    auto row = std::upper_bound(v.fp.rows.begin(), v.fp.rows.end(), p.y - rh, [](int64_t y, const auto& r) { return y < r.y; });
    for (; row != v.fp.rows.end() && row->y < p.y + p.height; ++row) {
      auto& intervals = occupied_rows[row - v.fp.rows.begin()];
      const std::pair<int64_t, int64_t> interval{p.x, p.x + p.width};
      if (sorted) {
        intervals.insert(std::lower_bound(intervals.begin(), intervals.end(), interval), interval);
      } else {
        intervals.push_back(interval);
      }
    }
  };
  for (const auto& p : obstacles) {
    add_obstacle(p, false);
  }
  const ph::Rect domain{double(first.x), double(first.y), double(first.x + first.count * sw), double(v.fp.rows.back().y + rh)};
  for (const auto& exclusion : ph::placement_exclusions(blockage_frame(v), domain)) {
    if (exclusion.kind == ph::Placement_mask::hard) {
      const auto& r = exclusion.rect;
      add_obstacle(Ann_place(std::llround(r.xl), std::llround(r.yl), std::llround(r.xh - r.xl), std::llround(r.yh - r.yl)), false);
    }
  }
  for (auto& intervals : occupied_rows) {
    std::sort(intervals.begin(), intervals.end());
  }
  for (size_t order = 0; order < edits.size(); ++order) {
    const auto index = edits[order];
    auto& c = v.cells[index];
    const auto seed = c.place;
    if (connectivity) {
      connectivity->prepare(index, seed.x);
    }
    const bool connected = connectivity && connectivity->active();
    double best = std::numeric_limits<double>::infinity();
    Ann_place chosen;
    size_t chosen_row = v.fp.rows.size();
    int64_t chosen_gap_lo = 0, chosen_gap_hi = 0;
    // Visit rows by their vertical lower bound. Once that alone exceeds the
    // best Manhattan displacement, no farther row can improve it. Resolve
    // equal-cost choices by original row order, as the exhaustive search did.
    size_t below = std::lower_bound(v.fp.rows.begin(), v.fp.rows.end(), seed.y, [](const auto& row, int64_t y) { return row.y < y; }) - v.fp.rows.begin();
    size_t above = below;
    while (below || above < v.fp.rows.size()) {
      const double lower_distance = below ? std::abs(double(v.fp.rows[below - 1].y - seed.y)) : std::numeric_limits<double>::infinity();
      const double upper_distance = above < v.fp.rows.size() ? std::abs(double(v.fp.rows[above].y - seed.y)) : std::numeric_limits<double>::infinity();
      if (std::min(lower_distance, upper_distance) > best) {
        break;
      }
      const size_t row_index = lower_distance <= upper_distance ? --below : above++;
      const auto& row = v.fp.rows[row_index];
      if (row.orientation == Orientation::FS && !tech.macros.at(c.macro).symmetry_x) {
        continue;
      }
      const bool fs = row.orientation == Orientation::FS;
      const double vertical = std::abs(double(row.y - seed.y)) + (connected ? connectivity->vertical(row.y, fs) : 0);
      if (vertical > best) {
        continue;
      }
      ++candidate_rows;
      const auto& occupied = occupied_rows[row_index];
      int64_t left = row.x;
      const int64_t right = row.x + row.count * sw;
      const auto consider = [&](int64_t lo, int64_t hi) {
        const auto gap_lo = lo, gap_hi = hi;
        lo = row.x + static_cast<int64_t>(std::ceil(double(lo - row.x) / sw)) * sw;
        hi = row.x + static_cast<int64_t>(std::floor(double(hi - c.place.width - row.x) / sw)) * sw;
        if (hi < lo) {
          return;
        }
        const auto evaluate = [&](int64_t x) {
          ++candidate_sites;
          const double distance = std::abs(double(x - seed.x)) + vertical + (connected ? connectivity->horizontal(x, fs) : 0);
          if (distance < best || (distance == best && (row_index < chosen_row || (connected && row_index == chosen_row && x < chosen.x)))) {
            chosen_row = row_index;
            chosen_gap_lo = gap_lo;
            chosen_gap_hi = gap_hi;
            best = distance;
            chosen = seed;
            chosen.x = x;
            chosen.y = row.y;
            chosen.orientation = row.orientation;
            chosen.status = Status::PLACED;
          }
        };
        if (!connected) {
          // Keep the legacy llround half-site choice, including clock-only or
          // disconnected cells when the opt-in coefficient is positive.
          const auto desired = row.x + std::llround(double(seed.x - row.x) / sw) * sw;
          evaluate(std::clamp<int64_t>(desired, lo, hi));
        } else {
          const double desired = std::clamp(connectivity->preferred_x(seed.x, fs), double(lo), double(hi));
          const auto lower = std::clamp<int64_t>(row.x + std::floor((desired - row.x) / sw) * sw, lo, hi);
          const auto upper = std::clamp<int64_t>(row.x + std::ceil((desired - row.x) / sw) * sw, lo, hi);
          evaluate(lower);
          if (upper != lower) {
            evaluate(upper);
          }
        }
      };
      for (const auto& [lo, hi] : occupied) {
        if (hi <= left || lo >= right) {
          continue;
        }
        consider(left, std::min(lo, right));
        left = std::max(left, hi);
        if (left >= right) {
          break;
        }
      }
      if (left < right) {
        consider(left, right);
      }
    }
    if (!std::isfinite(best)) {
      v.cells = original;
      return false;
    }
    if (traced.contains(c.name)) {
      trace.push_back({c.name, c.macro, seed, chosen, chosen_row, order, chosen_gap_lo, chosen_gap_hi});
    }
    if (connectivity) {
      connectivity->commit(index, chosen);
    }
    c.place = chosen;
    add_obstacle(chosen, true);
  }
  ph::Floorplan check = v.fp;
  check.components.clear();
  for (const auto& c : v.cells) {
    check.components.push_back({c.name, c.macro, c.place});
  }
  try {
    check_legality(tech, check, double(v.halo_x) / tech.dbu, double(v.halo_y) / tech.dbu, double(v.channel_x) / tech.dbu, double(v.channel_y) / tech.dbu);
  } catch (const std::runtime_error&) {
    v.cells = original;
    return false;
  }
  if (connectivity) {
    stats.connectivity_nets = connectivity->net_count();
    stats.connectivity_pins = connectivity->pin_count();
    stats.candidate_sites = candidate_sites;
    stats.candidate_rows = candidate_rows;
    stats.connectivity_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - connectivity_start).count();
  }
  stats.trace = std::move(trace);
  stats.used = true;
  stats.attempts = 1;
  stats.single_cell = true;
  stats.window = v.fp.die;
  for (size_t i = 0; i < v.cells.size(); ++i) {
    const auto& p = original[i].place;
    const auto& q = v.cells[i].place;
    stats.moved += p.x != q.x || p.y != q.y;
    stats.max_displacement_um = std::max(stats.max_displacement_um, (std::abs(double(p.x - q.x)) + std::abs(double(p.y - q.y))) / tech.dbu);
  }
  make_arrays(v, tech);
  return true;
}
dp::Result local_place(View& v, const ph::Technology& tech, const Options& options, const ph::Floorplan& reference, const std::vector<std::string>& forced,
                       Eco_stats& stats, const ph::Rect* window_hint, const std::map<std::string, std::pair<double, double>>* held, bool strict_window) {
  std::map<std::string, const ph::Component*> old;
  std::set<std::string> current, dirty(forced.begin(), forced.end());
  const bool frozen_exterior = options.freeze_eco_exterior;
  const bool explicit_window = frozen_exterior && options.edit_window.has_value() && !window_hint;
  for (const auto& c : reference.components) {
    old.emplace(c.name, &c);
  }
  ph::Rect bounds{std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(),
                  -std::numeric_limits<double>::infinity()};
  const auto include = [&](const Ann_place& p) { bounds = bounds.hull({double(p.x), double(p.y), double(p.x + p.width), double(p.y + p.height)}); };
  for (const auto& c : v.cells) {
    current.insert(c.name);
    if (eco_dirty(old, c)) {
      if (frozen_exterior && old.contains(c.name) && !dirty.contains(c.name)) {
        throw std::runtime_error("ECO changes an exterior cell: " + std::string(c.name));
      }
      dirty.insert(c.name);
    }
    if (dirty.contains(c.name)) {
      include(c.place);
    }
  }
  for (const auto& [name, c] : old) {
    if (!current.contains(name) || dirty.contains(name)) {
      if (frozen_exterior && !dirty.contains(name)) {
        throw std::runtime_error("ECO removes an exterior cell: " + name);
      }
      include(c->place);
    }
  }
  dp::Result metrics;
  if (!std::isfinite(bounds.xl)) {
    make_arrays(v, tech);
    if (options.route_handoff) {
      return metrics;
    }
    metrics.legal = dp::is_legal(v.design);
    if (metrics.legal) {
      return metrics;
    }
    if (frozen_exterior) {
      throw std::runtime_error("the ECO reference is not legal");
    }
    // A changed halo can invalidate an otherwise unchanged explicit reference.
    // Re-place its movable cells rather than accepting the stale geometry.
    for (const auto& c : v.cells) {
      if (!c.locked && c.place.status != Status::FIXED && c.place.status != Status::LOCKED) {
        include(c.place);
      }
    }
    if (!std::isfinite(bounds.xl)) {
      throw std::runtime_error("fixed reference violates placement clearance");
    }
  }
  if (window_hint) {  // The first window is the edited region, not just the hull of the changed cells
    bounds = bounds.hull(*window_hint);
  }
  stats.used = true;
  auto original = v.cells;  // the whole-core retry releases its cache locks
  const auto& first = v.fp.rows.front();
  const double sw = first.step, rh = std::llround(tech.sites.at(first.site).height * tech.dbu);
  const double core_xh = first.x + first.count * sw, core_yh = v.fp.rows.back().y + rh;
  for (unsigned attempt = 0; attempt < 32; ++attempt) {
    v.cells = original;
    const double margin = std::ldexp(2 * rh, attempt);
    ph::Rect window{std::max(double(first.x), first.x + std::floor((bounds.xl - first.x - margin) / sw) * sw),
                    std::max(double(first.y), first.y + std::floor((bounds.yl - first.y - margin) / rh) * rh),
                    std::min(core_xh, first.x + std::ceil((bounds.xh - first.x + margin) / sw) * sw),
                    std::min(core_yh, first.y + std::ceil((bounds.yh - first.y + margin) / rh) * rh)};
    if (strict_window) {
      window = *window_hint;
    }
    if (explicit_window) {  // the requested box, snapped outward to rows and sites; it never grows
      const auto& b = *options.edit_window;
      window = {std::max(double(first.x), first.x + std::floor((b.xl - first.x) / sw) * sw),
                std::max(double(first.y), first.y + std::floor((b.yl - first.y) / rh) * rh), std::min(core_xh, first.x + std::ceil((b.xh - first.x) / sw) * sw),
                std::min(core_yh, first.y + std::ceil((b.yh - first.y) / rh) * rh)};
    }
    const bool entire_core = window.xl == first.x && window.yl == first.y && window.xh == core_xh && window.yh == core_yh;
    stats.window = window;
    stats.attempts = attempt + 1;
    for (auto& c : v.cells) {
      const bool intersects = c.place.x < window.xh && c.place.x + c.place.width > window.xl && c.place.y < window.yh && c.place.y + c.place.height > window.yl;
      const bool contained
          = c.place.x >= window.xl && c.place.x + c.place.width <= window.xh && c.place.y >= window.yl && c.place.y + c.place.height <= window.yh;
      // Held standard cells may need a row/site snap from a dragged coordinate.
      // The ECO interact hook holds their targets during GP, then legalizes them.
      const bool exact_anchor = held && held->contains(c.name) && (!dirty.contains(c.name) || !tech.macros.at(c.macro).klass.starts_with("CORE"));
      c.locked |= frozen_exterior && !dirty.contains(c.name);
      c.locked |= (strict_window || explicit_window) ? (!contained || exact_anchor) : !intersects;
    }
    try {
      make_arrays(v, tech);
      auto& d = v.design;
      d.layout = {window.xl, window.yl, window.xh, window.yh, sw, rh};
      for (int i = 0; i < static_cast<int>(d.node_x.size()); ++i) {
        if (i < d.num_movable) {
          if (d.node_size_x[i] + 2 * d.node_halo_x[i] > window.xh - window.xl || d.node_size_y[i] + 2 * d.node_halo_y[i] > window.yh - window.yl) {
            throw std::runtime_error("ECO cell does not fit window");
          }
          d.node_x[i] = std::clamp(d.node_x[i], window.xl + d.node_halo_x[i], window.xh - d.node_size_x[i] - d.node_halo_x[i]);
          d.node_y[i] = std::clamp(d.node_y[i], window.yl + d.node_halo_y[i], window.yh - d.node_size_y[i] - d.node_halo_y[i]);
        } else if (d.node_size_x[i] > 0 && d.node_size_y[i] > 0) {
          // Clip obstacles to the local solver domain, preserving every pin's
          // absolute location and the physical object's original graph geometry.
          const auto x = d.node_x[i], y = d.node_y[i];
          const auto hx = d.node_halo_x[i], hy = d.node_halo_y[i];
          const auto xl = std::clamp(x - hx, window.xl, window.xh), yl = std::clamp(y - hy, window.yl, window.yh);
          const auto xh = std::clamp(x + d.node_size_x[i] + hx, window.xl, window.xh);
          const auto yh = std::clamp(y + d.node_size_y[i] + hy, window.yl, window.yh);
          d.node_x[i] = xl;
          d.node_y[i] = yl;
          d.node_size_x[i] = xh - xl;
          d.node_size_y[i] = yh - yl;
          d.node_halo_x[i] = d.node_halo_y[i] = 0;
          if (!d.node_orientation.empty() && (d.node_size_x[i] <= 0 || d.node_size_y[i] <= 0)) {
            // Clipped away: the solver takes no orientation on a point (the pin offsets above are already absolute).
            d.node_orientation[i] = decltype(d.node_orientation)::value_type{};
          }
          for (int k = d.flat_node2pin_start[i]; k < d.flat_node2pin_start[i + 1]; ++k) {
            const int p = d.flat_node2pin[k];
            d.pin_offset_x[p] += x - xl;
            d.pin_offset_y[p] += y - yl;
          }
        }
      }
      dp::Options control;
      control.seed = options.seed;
      control.max_iterations = explicit_window ? int(options.edit_window->iterations) : std::min(options.iterations, 60);
      control.bins_x = control.bins_y = std::min(options.bins, explicit_window ? 32 : 16);
      control.num_threads = options.threads;
      control.target_density = options.density;
      control.stop_overflow = options.stop_overflow;
      control.initial_density_weight = options.initial_density_weight;
      control.add_fillers = false;
      control.legalize = true;
      control.macro_only_legalize = options.route_handoff;
      control.detailed_place = !options.route_handoff;
      if (explicit_window && control.max_iterations > 1) {
        // The few movable cells already sit spread inside a locked exterior: random fillers would stir them, and the
        // default starting density weight is too weak to restore the overflow target within the iteration cap.
        control.add_fillers = true;
        control.fillers_in_whitespace = true;
        control.initial_density_weight = 1;
      }
      if (held && !held->empty()) {
        // Held cells keep their position through the window's GP (a hold, as in the interactive GP) and are then
        // legalized like any other cell.
        std::vector<dp::MovablePosition> pins;
        for (const auto& [name, pos] : *held) {
          const auto it = v.cell.find(name);
          if (it == v.cell.end() || int(it->second) >= d.num_movable) {
            continue;
          }
          const size_t i = it->second;
          pins.push_back({int(i), std::clamp(pos.first, window.xl + d.node_halo_x[i], window.xh - d.node_size_x[i] - d.node_halo_x[i]),
                          std::clamp(pos.second, window.yl + d.node_halo_y[i], window.yh - d.node_size_y[i] - d.node_halo_y[i]), 0});
        }
        control.detailed_place = false;  // detailed placement is HPWL-driven and would walk a held cell back
        control.before_legalize = [pins](dp::Design& physical) { gui_legalization_holds(physical, pins); };
        control.interact_interval = 1 << 30;  // only the first step of the solve
        control.interact = [pins](const dp::InteractView& view) {
          dp::InteractUpdate update;
          if (view.first) {
            update.pins = pins;
          }
          return update;
        };
      }
      if (!control.macro_only_legalize) {
        require_single_row_cell_legalization(d);
      }
      metrics = dreamplace(d, control);
      capture(v, tech, !options.route_handoff);
      ph::Floorplan check = v.fp;
      check.components.clear();
      std::map<std::string, const Cell*> before;
      for (const auto& c : original) {
        before.emplace(c.name, &c);
      }
      stats.moved = 0;
      stats.max_displacement_um = 0;
      for (auto& c : v.cells) {
        check.components.push_back({c.name, c.macro, c.place});
        const auto& p = before.at(c.name)->place;
        if (c.place.x != p.x || c.place.y != p.y) {
          ++stats.moved;
        }
        stats.max_displacement_um = std::max(stats.max_displacement_um, (std::abs(double(c.place.x) - p.x) + std::abs(double(c.place.y) - p.y)) / tech.dbu);
        c.locked = before.at(c.name)->locked;
      }
      if (options.route_handoff) {
        metrics.legal = false;
        check_fixed_and_macro_legality(tech, check, options);
      } else {
        check_legality(tech, check, options);
      }
      make_arrays(v, tech);
      return metrics;
    } catch (const std::runtime_error&) {
      if (strict_window || explicit_window) {
        v.cells = original;
        make_arrays(v, tech);
        throw;
      }
      if (entire_core) {
        // Changed blocks may need whitespace (or a new proxy's footprint) held by
        // cache-locked cells. Retry the whole core once with those unlocked;
        // FIXED/LOCKED status still pins real obstacles.
        if (!frozen_exterior && !stats.released_locks && std::any_of(original.begin(), original.end(), [](const Cell& c) { return c.locked; })) {
          stats.released_locks = true;
          for (auto& c : original) {
            c.locked = false;
          }
          --attempt;  // rerun the same whole-core window
          continue;
        }
        v.cells = original;
        make_arrays(v, tech);
        throw;
      }
    }
  }
  throw std::runtime_error("ECO window expansion exhausted");
}
}  // namespace place_impl
}  // namespace livehd::placement
