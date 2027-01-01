// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <algorithm>
#include <cmath>
#include <format>
#include <numeric>
#include <queue>
#include <tuple>

#include "chunk_geometry.hpp"
#include "chunk_slots.hpp"
#include "color_density.hpp"

namespace livehd::placement {
double Chunk_contact_grid::slots(int axis, double lo, double hi, double fallback_rate) const {
  if (lines[axis].empty()) {
    return (hi - lo) * fallback_rate;
  }
  int64_t slots = 0;
  for (const auto& t : lines[axis]) {
    const double first = std::max(0., std::ceil((lo + t.step - t.start) / t.step));
    const double last = std::min(double(t.count - 1), std::floor((hi - t.step - t.start) / t.step));
    slots += std::max(0., last - first + 1);
  }
  return slots * share;
}

namespace {
using Box = Chunk_box;
using Tiles = std::vector<Box>;
using Ids = std::vector<int>;
using Point = std::array<double, 2>;

double span(const Box& b, int k) { return b[k + 2] - b[k]; }
double area(const Box& b) { return span(b, 0) * span(b, 1); }
double overlap(const Box& a, const Box& b) {
  double value = 1;
  for (int k : {0, 1}) {
    value *= std::max(0., std::min(a[k + 2], b[k + 2]) - std::max(a[k], b[k]));
  }
  return value;
}
Box bounds(const Tiles& tiles) {
  auto box = tiles.front();
  for (const auto& t : tiles) {
    for (int k : {0, 1}) {
      box[k] = std::min(box[k], t[k]);
      box[k + 2] = std::max(box[k + 2], t[k + 2]);
    }
  }
  return box;
}

// A width and a height are integer numbers of different physical pitches.
// Transfer factors between the two counts so no rounding changes the area.
std::vector<int64_t> divisors(int64_t n) {
  std::vector<int64_t> values;
  for (int64_t i = 1; i <= n / i; ++i) {
    if (n % i) {
      continue;
    }
    values.push_back(i);
    if (i != n / i) {
      values.push_back(n / i);
    }
  }
  return values;
}
std::vector<Point> shapes(const Box& b, const Chunk_shape& shape, Point pitch) {
  const int64_t nx = std::llround(span(b, 0) / pitch[0]), ny = std::llround(span(b, 1) / pitch[1]);
  auto xs = divisors(nx), ys = divisors(ny);
  std::vector<Point> result;
  for (auto x : xs) {
    for (auto y : ys) {
      if (std::gcd(x, y) != 1) {
        continue;
      }
      const double w = double(nx / x) * y * pitch[0], h = double(ny / y) * x * pitch[1];
      if (w * h == area(b) && shape.fits({0, 0, w, h})) {
        result.push_back({w, h});
      }
    }
  }
  return result;
}
struct Demand {
  double area = 0;
  Point minimum{};
  void include(const Demand& other) {
    area += other.area;
    for (int k : {0, 1}) {
      minimum[k] = std::max(minimum[k], other.minimum[k]);
    }
  }
  Chunk_shape shape() const { return {Chunk_shape::adaptive_max_aspect, minimum}; }
};

struct Color {
  Demand demand;
  Point center{};
};

struct Leaf {
  Ids members;
  Chunk_shape shape;
  Tiles pieces;
  uint64_t bytes = 0;
  double reserved = 0;
};

// The lattice and the physical footprints determine the fine partition.
// Neither the requested worker count nor the worker budget enters this search.
struct Mosaic {
  const Point pitch;
  const std::vector<Box>& footprints;
  const std::vector<Floorplan_color>& groups;
  const Slot_packer& pack;
  std::vector<Color> colors;
  std::vector<Leaf> leaves;

  double coverage(const Ids& members, const Box& b) const {
    double total = 0;
    for (int i : members) {
      total += overlap(footprints[i], b);
    }
    return total;
  }

  // A T is three abutting rectangles aligned at one end. Its neighbors
  // occupy the other two corners. Rotate either way and exchange the
  // two neighbors. Changing the topology never changes any tile's area.
  bool tee(size_t first, const Box& box, int direct_axis = -1) {
    std::array<Tiles, 3> best;
    double highest = -1;
    for (int stem = 0; stem < (direct_axis < 0 ? 3 : 1); ++stem) {
      const auto& middle = leaves[first + stem];
      // The T spans this whole box. Even when each arm and the stem
      // fit individually, the outermost split can span a very long core.
      if (!middle.shape.fits(box)) {
        continue;
      }
      for (int flip : {1, 2}) {
        const int l = (stem + flip) % 3, r = (stem + 3 - flip) % 3;
        const auto& left = leaves[first + l];
        const auto& right = leaves[first + r];
        for (int x : {0, 1}) {
          if (direct_axis >= 0 && x != direct_axis) {
            continue;
          }
          const int y = x ^ 1;
          const auto dimensions = [&](const Leaf& corner) {
            if (direct_axis < 0) {
              return shapes(corner.pieces.front(), corner.shape, pitch);
            }
            // At a new split there is no allocation to preserve yet. Sample
            // widths on the site grid and at integral bank-column boundaries.
            std::vector<Point> sizes;
            const double lo = std::max(corner.shape.minimum[x], middle.shape.minimum[x]);
            const double hi = span(box, x) - 2 * middle.shape.minimum[x];
            if (lo > hi) {
              return sizes;
            }
            const auto add = [&](double width) {
              const double w = pitch[x] * std::ceil(width / pitch[x] - 1e-9);
              if (w < lo || w > hi) {
                return;
              }
              const double h
                  = std::max({corner.reserved / w, corner.shape.minimum[y], w / corner.shape.max_aspect, span(box, y) - w * middle.shape.max_aspect});
              Point size;
              size[x] = w;
              size[y] = pitch[y] * std::ceil(h / pitch[y] - 1e-9);
              if (corner.shape.fits({0, 0, size[0], size[1]})) {
                sizes.push_back(size);
              }
            };
            const double step = pitch[x] * std::max(1., std::ceil((hi - lo) / (64 * pitch[x])));
            for (double w = lo; w <= hi; w += step) {
              add(w);
            }
            add(hi);
            add(std::sqrt(corner.reserved));
            const double column = middle.shape.minimum[x] / 2;
            for (int m = 2; m <= 64 && m * column <= hi; ++m) {
              add(m * column);
            }
            std::ranges::sort(sizes);
            sizes.erase(std::unique(sizes.begin(), sizes.end()), sizes.end());
            return sizes;
          };
          const auto ls = dimensions(left), rs = dimensions(right);
          for (int top : {0, 2}) {
            struct Option {
              Box outer, arm;
              double gain;
            };
            const auto choices = [&](const Leaf& peer, const std::vector<Point>& sizes, int side) {
              std::vector<Option> result;
              for (auto dim : sizes) {
                if (dim[x] >= span(box, x) || dim[y] >= span(box, y)) {
                  continue;
                }
                auto corner = box;
                corner[x + 2 - side] = box[x + side] + (side ? -1 : 1) * dim[x];
                auto arm = corner;
                arm[y + top] = corner[y + 2 - top] = box[y + top] + (top ? -1 : 1) * dim[y];
                if (!middle.shape.fits(arm) || !pack(peer.members, {corner}, nullptr)) {
                  continue;
                }
                result.push_back({corner, arm, coverage(peer.members, corner) - coverage(middle.members, corner)});
              }
              return result;
            };
            const auto a = choices(left, ls, 0), b = choices(right, rs, 2);
            const double base = coverage(middle.members, box);
            for (const auto& u : a) {
              for (const auto& v : b) {
                const double score = base + u.gain + v.gain;
                if (score <= highest || area(u.outer) + area(v.outer) + middle.reserved > area(box) * (1 + 1e-12)) {
                  continue;
                }
                auto center = box;
                center[x] = u.arm[x + 2];
                center[x + 2] = v.arm[x];
                if (!middle.shape.fits(center)) {
                  continue;
                }
                Tiles pieces{u.arm, center, v.arm};
                if (!pack(middle.members, pieces, nullptr)) {
                  continue;
                }
                highest = score;
                best[l] = {u.outer};
                best[r] = {v.outer};
                best[stem] = std::move(pieces);
              }
            }
          }
        }
      }
    }
    if (highest >= 0) {
      for (int j = 0; j < 3; ++j) {
        leaves[first + j].pieces = std::move(best[j]);
      }
    }
    return highest >= 0;
  }

  // Four interlocking T tiles fill one rectangle. Rotate the bottom
  // tile through the four sides and test both windings. Only the fine
  // partition can allocate whitespace, never a later worker merge.
  void four_tees(size_t first, const Box& box) {
    std::array<std::array<double, 5>, 2> grid;
    for (int k : {0, 1}) {
      for (int s = 0; s <= 4; ++s) {
        grid[k][s] = box[k] + pitch[k] * std::round(span(box, k) * s / (4 * pitch[k]));
      }
      if (grid[k][4] != box[k + 2]) {
        return;
      }
    }
    double best = -1;
    for (bool mirror : {false, true}) {
      std::array<Tiles, 4> choices;
      // The three columns of the bottom T on a four-by-four grid.
      std::array<std::array<int, 4>, 3> base{
          {{1, 0, 2, 1}, {2, 0, 3, 2}, {3, 0, 4, 1}}
      };
      for (auto& parts : choices) {
        for (auto& b : base) {
          auto [l, d, r, u] = b;
          parts.push_back({grid[0][mirror ? 4 - r : l], grid[1][d], grid[0][mirror ? 4 - l : r], grid[1][u]});
          b = {4 - u, l, 4 - d, r};
        }
        if (parts.back() < parts.front()) {
          std::ranges::reverse(parts);
        }
      }
      std::array<std::array<double, 4>, 4> scores;
      for (int i = 0; i < 4; ++i) {
        const auto& t = leaves[first + i];
        for (int j = 0; j < 4; ++j) {
          auto& slot = choices[j];
          auto& score = scores[i][j];
          score = -INFINITY;
          if (t.shape.fits(bounds(slot)) && std::ranges::all_of(slot, [&](const auto& b) { return t.shape.fits(b); })
              && area(slot[0]) + area(slot[1]) + area(slot[2]) >= t.reserved && pack(t.members, slot, nullptr)) {
            score = coverage(t.members, slot[0]) + coverage(t.members, slot[1]) + coverage(t.members, slot[2]);
          }
        }
      }
      std::array<int, 4> permutation{0, 1, 2, 3};
      do {
        double value = 0;
        for (int i = 0; i < 4; ++i) {
          value += scores[i][permutation[i]];
        }
        if (value > best) {
          best = value;
          for (int i = 0; i < 4; ++i) {
            leaves[first + i].pieces = choices[permutation[i]];
          }
        }
      } while (std::next_permutation(permutation.begin(), permutation.end()));
    }
  }

  Leaf leaf(const Ids& ids, const Box& box) const {
    Demand d;
    Leaf l;
    l.pieces = {box};
    for (int j : ids) {
      d.include(colors[j].demand);
      const auto& c = groups[j];
      l.members.insert(l.members.end(), c.members.begin(), c.members.end());
      l.bytes += std::min(c.bytes, UINT64_MAX - l.bytes);
    }
    l.reserved = d.area;
    l.shape = d.shape();
    return l;
  }

  struct Split {
    Box low, high;
    Ids before, after;
    double loss = INFINITY;
  };
  Split choose(const Ids& ids, const Box& box) const {
    Split best;
    const auto count = ids.size();
    const double room = area(box);
    for (int k : {0, 1}) {
      const int t = k ^ 1;
      auto order = ids;
      std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return colors[a].center[k] < colors[b].center[k]; });
      std::vector<Demand> right(count + 1);
      for (size_t j = count; j-- > 0;) {
        right[j] = right[j + 1];
        right[j].include(colors[order[j]].demand);
      }
      // Screen by balance before computing exact overlap and packing.
      struct Cut {
        double penalty;
        size_t n;
        double at;
      };
      std::vector<Cut> candidates;
      Demand left;
      const double across = span(box, t);
      const auto need
          = [&](const Demand& d) { return std::ceil(std::max({d.minimum[k], across / Chunk_shape::adaptive_max_aspect, d.area / across}) / pitch[k] - 1e-10); };
      for (size_t n = 1; n < count; ++n) {
        left.include(colors[order[n - 1]].demand);
        const auto& other = right[n];
        const double lo = need(left), hi = std::floor(span(box, k) / pitch[k] + 1e-9) - need(other);
        if (lo > hi) {
          continue;
        }
        const double fraction = left.area / right[0].area;
        const double at = box[k] + pitch[k] * std::clamp(std::round(fraction * span(box, k) / pitch[k]), lo, hi);
        const double penalty = room * (.025 * std::abs(.5 - fraction) + .02 * std::abs(.5 - double(n) / count));
        candidates.push_back({penalty, n, at});
      }
      std::stable_sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) { return a.penalty < b.penalty; });
      for (auto [penalty, n, at] : candidates) {
        if (penalty >= best.loss) {
          break;
        }
        auto a = box, b = box;
        a[k + 2] = b[k] = at;
        double loss = penalty;
        for (size_t j = 0; j < count && loss < best.loss; ++j) {
          const auto& group = groups[order[j]];
          loss += coverage(group.members, box) - coverage(group.members, j < n ? a : b);
        }
        if (loss >= best.loss) {
          continue;
        }
        Ids before(order.begin(), order.begin() + n), after(order.begin() + n, order.end());
        const auto u = leaf(before, a), v = leaf(after, b);
        if (u.shape.fits(a) && v.shape.fits(b) && pack(u.members, u.pieces, nullptr) && pack(v.members, v.pieces, nullptr)) {
          best = {a, b, std::move(before), std::move(after), loss};
        }
      }
    }
    return best;
  }
  // A through cut can be impossible even though both corners of a bank
  // can host other colors. Give the dominant color a stem, then refine
  // the two corner regions independently.
  bool split_bank(Ids ids, Box box) {
    const auto heaviest = std::ranges::max_element(ids, {}, [&](int i) { return colors[i].demand.area; });
    const int bank = *heaviest;
    if (colors[bank].demand.area < .5 * area(box)) {
      return false;
    }
    ids.erase(heaviest);
    const auto first = leaves.size();
    leaves.push_back(leaf({bank}, box));
    for (int k : {0, 1}) {
      std::stable_sort(ids.begin(), ids.end(), [&](int i, int j) { return colors[i].center[k] < colors[j].center[k]; });
      for (size_t offset = 0; offset < ids.size() - 1; ++offset) {
        const size_t n = offset % 2 ? (ids.size() + 1 + offset) / 2 : (ids.size() - offset) / 2;
        if (n == 0 || n >= ids.size()) {
          continue;
        }
        const Ids a(ids.begin(), ids.begin() + n), b(ids.begin() + n, ids.end());
        leaves.push_back(leaf(a, box));
        leaves.push_back(leaf(b, box));
        const bool fit = tee(first, box, k);
        const auto left = leaves[first + 1].pieces.front(), right = leaves[first + 2].pieces.front();
        leaves.resize(first + 1);
        if (fit) {
          split(a, left);
          split(b, right);
          return true;
        }
      }
    }
    leaves.resize(first);
    return false;
  }

  void split(const Ids& ids, Box box) {
    const auto first = leaves.size();
    if (ids.size() > 1) {
      const auto cut = choose(ids, box);
      if (std::isfinite(cut.loss)) {
        split(cut.before, cut.low);
        split(cut.after, cut.high);
        if (leaves.size() - first == 3) {
          tee(first, box);
        } else if (leaves.size() - first == 4) {
          four_tees(first, box);
        }
        return;
      }
    }
    if (ids.size() < 3 || !split_bank(ids, box)) {
      leaves.push_back(leaf(ids, box));
    }
  }
};

struct Region {
  Box box;
  struct Contact {
    double length = 0, slots = 0;
    void operator+=(const Contact& other) {
      length += other.length;
      slots += other.slots;
    }
    double pressure(double count) const { return count / std::max(1., slots); }
  };
  std::map<int, Contact> contact;
  struct Incidence {
    double links, affinity;
  };
  std::map<int, Incidence> pins;
  Ids tiles;
  uint64_t bytes;
  size_t cells = 0, incidences = 0;
  double area = 0, perimeter = 0, signals = 0, affinity = 0;
  bool exterior = false;
  std::string_view family;
  int generation = 0;
};

void adjacency(std::vector<Region>& regions, const std::vector<Leaf>& leaves, Box core, const Chunk_contact_grid& grid, double rate) {
  // Match opposite edges with a sweep, including both sides of a T stem.
  struct Edge {
    double from, to;
    int id;
  };
  for (int k : {0, 1}) {
    const int t = k ^ 1;
    std::map<double, std::array<std::vector<Edge>, 2>> lines;
    for (size_t j = 0; j < leaves.size(); ++j) {
      for (const auto& r : leaves[j].pieces) {
        for (int side : {0, 1}) {
          const double pos = r[k + 2 * side];
          lines[pos][side].push_back({r[t], r[t + 2], int(j)});
          regions[j].exterior |= pos == core[k + 2 * side];
          regions[j].perimeter += span(r, t);
        }
      }
    }
    for (auto& [pos, lists] : lines) {
      for (auto& edges : lists) {
        std::ranges::sort(edges, {}, &Edge::from);
      }
      auto& [a, b] = lists;
      for (size_t i = 0, j = 0; i < a.size() && j < b.size();) {
        auto u = a[i], v = b[j];
        const double lo = std::max(u.from, v.from), hi = std::min(u.to, v.to), len = hi - lo;
        if (len > 0) {
          if (u.id == v.id) {
            regions[u.id].perimeter -= 2 * len;
          } else {
            const Region::Contact contact{len, grid.slots(t, lo, hi, rate)};
            regions[u.id].contact[v.id] += contact;
            regions[v.id].contact[u.id] += contact;
          }
        }
        i += u.to <= v.to;
        j += v.to <= u.to;
      }
    }
  }
}

// A hole appears exactly when removing the combined region from the
// edge-adjacency graph cuts some other live region off from the exterior.
bool encloses(const std::vector<Region>& regions, int a, int b) {
  std::vector<bool> seen(regions.size());
  seen[a] = seen[b] = true;
  Ids queue;
  size_t count = 0;
  for (size_t i = 0; i < regions.size(); ++i) {
    if (!seen[i] && !regions[i].tiles.empty()) {
      ++count;
      if (regions[i].exterior) {
        seen[i] = true;
        queue.push_back(i);
      }
    }
  }
  for (size_t i = 0; i < queue.size(); ++i) {
    for (auto [j, length] : regions[queue[i]].contact) {
      if (!seen[j]) {
        seen[j] = true;
        queue.push_back(j);
      }
    }
  }
  return count != queue.size();
}

double shared(const Region& a, const Region& b, bool by_links) {
  if (a.pins.size() > b.pins.size()) {
    return shared(b, a, by_links);
  }
  double n = 0;
  for (auto [id, weight] : a.pins) {
    if (b.pins.contains(id)) {
      n += by_links ? weight.links : weight.affinity;
    }
  }
  return n;
}

using Order = Chunk_plan::Merge_order;
using Edge_demand = std::map<std::pair<int, int>, double>;
struct Collapse_result {
  size_t live;
  double removed;
};
Collapse_result collapse(const Chunk_plan& plan, std::vector<Region>& regions, std::vector<unsigned>& degree, uint64_t capacity, size_t target, double min_span,
                         double tracks, Order order, const std::function<void(size_t, double)>& probe = {}, const Edge_demand* overloaded = nullptr) {
  using Move = std::tuple<int, double, double, int, int, int, int>;
  std::priority_queue<Move, std::vector<Move>, std::greater<>> moves;
  using Deferred = std::pair<size_t, Move>;
  std::priority_queue<Deferred, std::vector<Deferred>, std::greater<>> deferred;
  size_t live = 0;
  size_t total = 0;
  for (const auto& r : regions) {
    if (!r.tiles.empty()) {
      ++live;
      total += r.cells;
    }
  }
  // Prefer a merge of at most two average workers. A dense cluster
  // would otherwise keep accumulating even more neighbors, marooning
  // tiny islands. Reconsider larger pairs as the average grows. The
  // smallest feasible pair can always proceed if nothing fits.
  const auto allowance = [&] { return 2 * total / live; };
  const auto offer = [&](int i, int j, Region::Contact edge) {
    const auto& a = regions[i];
    const auto& b = regions[j];
    const auto length = edge.length;
    if (a.bytes > capacity || b.bytes > capacity - a.bytes || length < min_span) {
      return;
    }
    const auto box = bounds({a.box, b.box});
    if (!Chunk_shape{Chunk_shape::adaptive_max_aspect, {}}.fits(box) || plan.route_workspace(box, a.cells + b.cells, a.incidences + b.incidences) > capacity) {
      return;
    }
    if (overloaded) {
      const auto it = overloaded->find({i, j});
      if (it != overloaded->end()) {
        moves.emplace(0, -edge.pressure(it->second), -it->second, i, j, a.generation, b.generation);
      }
      return;
    }
    // Each common net removes one physical link, even when the net
    // still visits other workers. A short, heavily used seam has few
    // escape tracks. Let its traffic outweigh the bias toward small
    // pairs while keeping the memory and geometry tests hard.
    const bool by_links = order != Order::compact;
    const double common = shared(a, b, by_links);
    const double affinity = common / std::max(1., by_links ? std::min(a.signals, b.signals) : std::min(a.affinity, b.affinity));
    const double pressure = tracks > 0 ? edge.pressure(common) : 0;
    const double border = 2 * length / std::min(a.perimeter, b.perimeter);
    const double family = a.family == b.family ? 1 : 2;
    const double work = std::sqrt(std::max(1., double(a.bytes)) * std::max(1., double(b.bytes)));
    const double benefit = by_links ? common * (1 + affinity + std::min(pressure, 1.)) : affinity * std::log1p(common);
    const double cost = family * (by_links ? std::sqrt(work) : work) * area(box) / (a.area + b.area) / ((1 + border) * (1 + benefit));
    // In matching order join the busiest disjoint pairs first. Each
    // merged region waits a round, so one busy endpoint cannot grow
    // repeatedly while its neighbors still have strong pairs to form.
    const bool match = order == Order::matching;
    Move move{match ? std::max(a.generation, b.generation) : 0, match ? -common : 0, cost, i, j, a.generation, b.generation};
    if (order == Order::crossings && a.cells + b.cells > allowance()) {
      deferred.emplace(a.cells + b.cells, move);
    } else {
      moves.push(move);
    }
  };
  for (size_t i = 0; i < regions.size(); ++i) {
    for (auto [j, edge] : regions[i].contact) {
      if (int(i) < j) {
        offer(i, j, edge);
      }
    }
  }
  double removed = 0;
  if (probe) {
    probe(live, removed);
  }
  while (live > target && (!moves.empty() || !deferred.empty())) {
    while (!deferred.empty() && (moves.empty() || deferred.top().first <= allowance())) {
      moves.push(deferred.top().second);
      deferred.pop();
    }
    auto [round, gain, cost, i, j, gi, gj] = moves.top();
    moves.pop();
    auto& a = regions[i];
    auto& b = regions[j];
    if (gi != a.generation || gj != b.generation || encloses(regions, i, j)) {
      continue;
    }
    a.box = bounds({a.box, b.box});
    a.bytes += b.bytes;
    a.cells += b.cells;
    a.incidences += b.incidences;
    a.area += b.area;
    a.exterior |= b.exterior;
    a.perimeter += b.perimeter - 2 * a.contact.at(j).length;
    a.contact.erase(j);
    if (a.family != b.family) {
      a.family = {};
    }
    a.tiles.insert(a.tiles.end(), b.tiles.begin(), b.tiles.end());
    // After merging maps the duplicate keys left in b are precisely
    // the shared hyperedges. Drop a net when its last boundary goes away.
    a.signals += b.signals;
    a.affinity += b.affinity;
    a.pins.merge(b.pins);
    for (auto [id, weight] : b.pins) {
      removed += weight.links;
      a.signals -= weight.links;
      a.affinity -= weight.affinity;
      if (--degree[id] == 1) {
        a.pins.erase(id);
        a.signals -= weight.links;
        a.affinity -= weight.affinity;
      }
    }
    b.pins.clear();
    for (auto [peer, edge] : b.contact) {
      if (peer != i) {
        a.contact[peer] += edge;
        auto& other = regions[peer].contact;
        other.erase(j);
        other[i] += edge;
      }
    }
    a.generation = std::max(a.generation, b.generation) + 1;
    ++b.generation;
    b.tiles.clear();
    b.contact.clear();
    if (!overloaded) {
      for (auto [peer, edge] : a.contact) {
        offer(i, peer, edge);
      }
    }
    --live;
    if (probe) {
      probe(live, removed);
    }
  }
  return {live, removed};
}

// Estimate actual traffic on shared edges, including a worker that only
// passes a net through. Bundle nets with identical endpoints. As in the
// track allocator, grow one tree per bundle by shortest hops from the
// connected set. We do not have driver order or occupied tracks yet.
void estimate_crossings(Chunk_plan::Trial& t, const std::vector<Region>& regions, size_t nets, double tracks, Edge_demand* overloaded = nullptr) {
  if (t.homes < 2 || t.terminals == 0) {
    return;
  }
  std::vector<Ids> ends(nets);
  std::vector<double> weight(nets);
  for (int i = 0; i < int(regions.size()); ++i) {
    for (auto [id, pin] : regions[i].pins) {
      ends[id].push_back(i);
      weight[id] = pin.links;
    }
  }
  std::map<Ids, double> bundles;
  for (size_t id = 0; id < nets; ++id) {
    if (!ends[id].empty()) {
      bundles[std::move(ends[id])] += weight[id];
    }
  }
  Edge_demand demand;
  Ids parent(regions.size()), queue;
  std::vector<bool> pending(regions.size());
  for (const auto& [homes, count] : bundles) {
    if (homes.size() == 2 && regions[homes[0]].contact.contains(homes[1])) {
      demand[{homes[0], homes[1]}] += count;
      continue;
    }
    for (int j : homes) {
      pending[j] = true;
    }
    Ids tree{homes.front()};
    pending[tree.front()] = false;
    for (size_t added = 1; added < homes.size(); ++added) {
      std::ranges::fill(parent, -1);
      queue = tree;
      for (int j : tree) {
        parent[j] = j;
      }
      int leaf = -1;
      for (size_t k = 0; k < queue.size() && leaf < 0; ++k) {
        const int i = queue[k];
        for (const auto& [j, span] : regions[i].contact) {
          if (parent[j] >= 0) {
            continue;
          }
          parent[j] = i;
          if (pending[j]) {
            leaf = j;
            break;
          }
          queue.push_back(j);
        }
      }
      if (leaf < 0) {
        throw Chunk_plan_infeasible("fp_plan: disconnected worker adjacency");
      }
      pending[leaf] = false;
      for (int j = leaf; parent[j] != j; j = parent[j]) {
        demand[std::minmax(j, parent[j])] += count;
        tree.push_back(j);
      }
    }
    t.feedthroughs += count * (tree.size() - homes.size());
  }
  if (tracks > 0) {
    for (const auto& [edge, count] : demand) {
      const auto& contact = regions[edge.first].contact.at(edge.second);
      t.peak_pressure = std::max(t.peak_pressure, contact.pressure(count));
      if (overloaded && count > contact_merge_fraction * contact.slots) {
        overloaded->emplace(edge, count);
      }
    }
  }
}

// A greedy merge can save many links locally yet leave two large
// connected regions on opposite sides of the final cut. Compare
// disjoint pairs, load-balanced merges and compact hierarchy merges
// on the same tiles. Count physical links even for broadcasts.
Chunk_plan::Trial select_cut(Chunk_plan& p, const std::vector<Region>& initial, const std::vector<unsigned>& degrees, uint64_t capacity, size_t target,
                             double min_span, double work, double tracks, double links) {
  size_t total = 0, homes = 0;
  double bytes = 0, core_area = 0;
  for (const auto& r : initial) {
    if (r.tiles.empty()) {
      continue;
    }
    ++homes;
    core_area += r.area;
    total += r.cells;
    bytes += r.bytes;
  }
  // Charge all sequences against the work estimate. A fixed target
  // scores only the requested stop (or the closest feasible count).
  const auto budget = work * total * std::log2(1. + total);
  constexpr std::array orders{Order::matching, Order::crossings, Order::compact};
  const auto count = std::min<double>(homes, std::floor(budget / (orders.size() * (initial.size() + degrees.size()))));
  const bool learn = count >= 2 && tracks > 0;
  const double ratio = learn ? std::pow(double(homes), 1. / (count - 1)) : 1;
  std::map<size_t, Chunk_plan::Trial, std::greater<>> best;
  for (auto order : orders) {
    auto regions = initial;
    auto degree = degrees;
    size_t next = homes, last = next;
    double savings = 0;
    const auto sample = [&](size_t live, double removed) {
      Chunk_plan::Trial t{live};
      t.order = order;
      t.terminals = 2 * (links - removed);
      double serial = 0, underfilled = 0, largest_grid = 0, excluded = 0;
      for (const auto& r : regions) {
        if (r.tiles.empty()) {
          continue;
        }
        t.peak_cells = std::max(t.peak_cells, r.cells);
        serial += r.cells * std::log2(1. + r.cells);
        largest_grid = std::max(largest_grid, area(r.box));
        excluded += std::max(0., area(r.box) - r.area);
        // A nearly empty island can win by cutting almost no nets.
        // Count a worker as useful if it carries a sample of logic
        // or its share of the memory load (e.g. a large macro).
        if (r.cells < density_min_cells) {
          const double share = r.bytes * double(live) / std::max(1., bytes);
          underfilled += std::max(0., 1. - std::max(share, double(r.cells) / density_min_cells));
        }
      }
      estimate_crossings(t, regions, degrees.size(), tracks);
      // Estimate both total placement work and the longest job. Every cut
      // pin requires a terminal, access, and routing in its worker. Avoid a
      // saturated seam even when the cell counts are perfectly balanced.
      // Charge setup of the timing graph and routing grid for each new
      // worker. Two independently sampled neighborhoods are the smallest
      // useful local comparison. A tight memory budget can still force cuts.
      // Score the tracks the allocator tries first. A pin that fills
      // a gap also consumes escape space for its neighbors.
      const double pressure = t.preferred_pressure();
      // A split requires a chip-wide pass to assemble worker frames and
      // parasitics for connected clock planning. Charge one linear scan
      // in the same units as the workers' n log n placement work.
      if (live > 1) {
        serial += total;
      }
      // Each link also needs a metal bridge in the chip-wide check, even
      // when its two local access routes meet at a short shared boundary.
      constexpr double link_work = 2 * 3 + 1;  // terminal, access and route at both ends, then one bridge
      // A rectilinear worker still builds a grid over its entire box.
      // Charge the duplicated part once in total work and use the larger
      // of logic and grid fractions to estimate the longest worker.
      const double cells_per_area = p.predictor.context.starts_with(route_memory_prefix) && core_area > 0 ? total / core_area : 0;
      const double peak = std::max(double(t.peak_cells), largest_grid * cells_per_area);
      t.score = serial / std::log2(1. + std::max<size_t>(1, total)) + peak + excluded * cells_per_area + link_work * t.estimated_crossings()
                + total * (pressure * pressure + underfilled) + 2 * density_min_cells * (live - 1);
      auto [it, fresh] = best.try_emplace(live, t);
      if (!fresh && t.score < it->second.score) {
        it->second = t;
      }
    };
    collapse(p, regions, degree, capacity, learn ? 1 : target, min_span, tracks, order, [&](size_t live, double removed) {
      last = live;
      savings = removed;
      if (learn && live <= next) {
        next = std::min(live - 1, size_t(std::round(live / ratio)));
        sample(live, removed);
      }
    });
    if (!learn) {
      sample(last, savings);
    }
  }
  if (!learn) {
    p.tile_trials.push_back(best.rbegin()->second);
    return best.rbegin()->second;
  }
  for (const auto& [live, trial] : best) {
    p.tile_trials.push_back(trial);
  }
  return *std::ranges::min_element(p.tile_trials, {}, &Chunk_plan::Trial::score);
}
}  // namespace

void tile_colors(Chunk_plan& p, Box core, const std::vector<Floorplan_color>& groups, const std::vector<Chunk_object>& objects, double flop,
                 const std::map<std::vector<int>, unsigned>& nets, uint64_t capacity, size_t target, const Slot_packer& pack, double learn_work,
                 double tracks_per_dbu, const Chunk_contact_grid& contacts) {
  // More workers cannot separate a memory from its color. Distinguish
  // this lower bound from colors sharing a tile for geometric reasons.
  if (const auto largest = std::ranges::max_element(groups, {}, &Floorplan_color::bytes); largest != groups.end() && largest->bytes > capacity) {
    const auto& first = objects[largest->members.front()];
    const auto& id = first.color_id.empty() ? first.id : first.color_id;
    const auto macros = std::ranges::count_if(largest->members, [&](int i) { return objects[i].macro; });
    throw Chunk_plan_infeasible(std::format("fp_plan: indivisible color group '{}' (macro count {}) needs an estimated {} bytes, {} available after baseline",
                                            id, macros, largest->bytes, capacity));
  }
  p.seeds.resize(objects.size());
  Mosaic mosaic{p.pitch, p.global_footprints, groups, pack, {}, {}};
  Ids ids;
  for (const auto& group : groups) {
    ids.push_back(mosaic.colors.size());
    auto& c = mosaic.colors.emplace_back();
    Point largest{};
    for (int i : group.members) {
      const auto& b = p.global_footprints[i];
      c.demand.area += area(b);
      for (int k : {0, 1}) {
        c.center[k] += area(b) * (b[k] + b[k + 2]) * .5;
        c.demand.minimum[k] = std::max(c.demand.minimum[k], k ? objects[i].height : objects[i].width);
        if (objects[i].macro) {
          largest[k] = std::max(largest[k], std::round(span(b, k) / p.pitch[k]) * p.pitch[k]);
        }
      }
    }
    for (int k : {0, 1}) {
      c.center[k] /= c.demand.area;
      c.demand.minimum[k] = std::max({c.demand.minimum[k], 2 * largest[k], largest[k] + 8 * flop});
    }
  }
  mosaic.split(ids, core);
  const auto& leaves = mosaic.leaves;
  std::vector<Region> regions(leaves.size());
  std::vector<int> owner(objects.size());
  std::vector<std::string_view> scope(objects.size());
  for (const auto& g : groups) {
    for (int i : g.members) {
      scope[i] = g.family;
    }
  }
  for (size_t j = 0; j < leaves.size(); ++j) {
    const auto& tile = leaves[j];
    if (tile.bytes > capacity) {
      throw Chunk_plan_infeasible(std::format("fp_plan: floorplan tile {} holds multiple colors and needs an estimated {} bytes, {} available after baseline",
                                              j, tile.bytes, capacity));
    }
    if (!pack(tile.members, tile.pieces, &p.seeds)) {
      throw Chunk_plan_infeasible("fp_plan: a tile cannot pack its padded macros");
    }
    auto& r = regions[j];
    r.box = bounds(tile.pieces);
    for (int i : tile.members) {
      r.cells += objects[i].cells;
      r.incidences += objects[i].pins + objects[i].nets;
    }
    if (const auto need = p.route_workspace(r.box, r.cells, r.incidences); need > capacity) {
      throw Chunk_plan_infeasible(
          std::format("fp_plan: routing grid and cells of tile {} need an estimated {} bytes, {} available after baseline", j, need, capacity));
    }
    // The shelf test establishes capacity. Assign the actual memories by
    // proximity to their global positions, independent of input order.
    std::vector<Macro_slot> bank;
    for (int i : tile.members) {
      if (objects[i].macro) {
        const auto& b = p.global_footprints[i];
        bank.push_back({
            p.seeds[i], {.5 * (b[0] + b[2]), .5 * (b[1] + b[3])}
        });
      }
    }
    fit_macro_slots(bank, r.box, p.pitch, {}, tile.pieces);
    size_t next_slot = 0;
    r.tiles.push_back(j);
    r.bytes = tile.bytes;
    r.family = scope[tile.members.front()];
    for (int i : tile.members) {
      owner[i] = j;
      if (objects[i].macro) {
        p.seeds[i] = bank[next_slot++].box;
      } else {
        const auto& footprint = p.global_footprints[i];
        const auto& piece = *std::ranges::max_element(tile.pieces, {}, [&](const Box& b) { return overlap(b, footprint); });
        auto& seed = p.seeds[i];
        for (int k : {0, 1}) {
          const double width = std::max(span(footprint, k), k ? objects[i].height : objects[i].width);
          const double pitch = p.pitch[k], length = std::min(span(piece, k), pitch * std::ceil(width / pitch));
          const double desired = .5 * (footprint[k] + footprint[k + 2] - length);
          seed[k] = std::clamp(piece[k] + pitch * std::round((desired - piece[k]) / pitch), piece[k], piece[k + 2] - length);
          seed[k + 2] = seed[k] + length;
        }
      }
      if (scope[i] != r.family) {
        r.family = {};
      }
    }
    for (const auto& b : tile.pieces) {
      r.area += area(b);
      p.fine_overlap += mosaic.coverage(tile.members, b);
    }
    p.fine_tiles.push_back({tile.pieces, tile.members});
  }
  adjacency(regions, leaves, core, contacts, tracks_per_dbu);
  // A net visiting k homes needs at least k-1 connections. Count one
  // incidence per home, independent of the number of local sinks.
  double links = 0;
  std::vector<unsigned> degree;
  Ids taps;
  for (const auto& [ends, multiplicity] : nets) {
    taps.clear();
    for (int i : ends) {
      taps.push_back(owner[i]);
    }
    std::ranges::sort(taps);
    taps.erase(std::unique(taps.begin(), taps.end()), taps.end());
    if (taps.size() < 2) {
      continue;
    }
    const double weight = multiplicity;
    links += weight * (taps.size() - 1);
    for (int j : taps) {
      const double affinity = weight / (taps.size() - 1);
      regions[j].pins.emplace(degree.size(), Region::Incidence{weight, affinity});
      regions[j].signals += weight;
      regions[j].affinity += affinity;
    }
    degree.push_back(taps.size());
  }
  // A target is a hint. First eliminate saturated cuts in the fine tiling,
  // then check again after ordinary coarsening changes the crossing trees.
  // Take disjoint pairs per round and recompute demand before a newly merged
  // worker can absorb another neighbor. A forced split still obeys memory.
  size_t live = regions.size();
  const auto join_busy = [&] {
    if (tracks_per_dbu <= 0) {
      return;
    }
    while (true) {
      Edge_demand busy;
      Chunk_plan::Trial t{live};
      t.terminals = 2 * links;
      estimate_crossings(t, regions, degree.size(), tracks_per_dbu, &busy);
      if (live == regions.size()) {
        p.initial_contact_pressure = t.peak_pressure;
      }
      p.final_contact_pressure = t.peak_pressure;
      p.congested_boundaries = busy.size();
      if (busy.empty()) {
        return;
      }
      auto round = collapse(p, regions, degree, capacity, 1, 8 * flop, tracks_per_dbu, Order::matching, {}, &busy);
      if (round.live == live) {
        // A very short shared edge may itself be too narrow to join.
        // Absorbing a common neighbor extends that edge by the tracks
        // facing the other endpoint. Recheck after one such extension.
        Edge_demand extensions;
        for (const auto& [pair, count] : busy) {
          const auto [a, b] = pair;
          const auto& left = regions[a].contact;
          const auto& right = regions[b].contact;
          const double excess = count - contact_merge_fraction * left.at(b).slots;
          for (const auto& [k, ak] : left) {
            const auto bk = right.find(k);
            if (bk == right.end()) {
              continue;
            }
            const auto extend = [&](int i, double extra) {
              if (extra > 0) {
                extensions[std::minmax(i, k)] += std::min(excess, contact_merge_fraction * extra);
              }
            };
            extend(a, bk->second.slots);
            extend(b, ak.slots);
          }
        }
        if (extensions.empty()) {
          return;
        }
        round = collapse(p, regions, degree, capacity, live - 1, 8 * flop, tracks_per_dbu, Order::matching, {}, &extensions);
        if (round.live == live) {
          return;
        }
        ++p.contact_extensions;
      }
      p.congested_merges += live - round.live;
      live = round.live;
      links -= round.removed;
    }
  };
  join_busy();
  if (live > 1 && target < live) {
    const auto trial = select_cut(p, regions, degree, capacity, target, 8 * flop, learn_work, tracks_per_dbu, links);
    if (trial.homes < live) {
      const auto result = collapse(p, regions, degree, capacity, trial.homes, 8 * flop, tracks_per_dbu, trial.order);
      live = result.live;
      links -= result.removed;
      join_busy();
    }
  }
  for (auto& region : regions) {
    if (region.tiles.empty()) {
      continue;
    }
    auto& c = p.chunks.emplace_back();
    c.box = region.box;
    for (int j : region.tiles) {
      const auto& leaf = leaves[j];
      c.objects.insert(c.objects.end(), leaf.members.begin(), leaf.members.end());
      if (region.area != area(c.box)) {
        c.region.insert(c.region.end(), leaf.pieces.begin(), leaf.pieces.end());
      }
    }
    std::ranges::sort(c.objects);
    if (c.region.empty()) {
      p.selected_overlap += mosaic.coverage(c.objects, c.box);
    } else {
      for (const auto& b : c.region) {
        p.selected_overlap += mosaic.coverage(c.objects, b);
      }
    }
  }
}
}  // namespace livehd::placement
