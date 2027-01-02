// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "fp_chunks.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <numeric>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <utility>

#include "chunk_cut.hpp"
#include "chunk_demand.hpp"
#include "chunk_family.hpp"
#include "chunk_templates.hpp"
#include "chunk_topology.hpp"
#include "fnv1a.hpp"
#include "io_spacing.hpp"

namespace livehd::placement {
namespace {
using Point = std::array<double, 2>;

std::optional<Point> saved_point(const Fp_chunk& c, const Chunk_port& port, const rapidjson::Value& tap, bool require_endpoints) {
  if (!tap.IsObject() || !tap.HasMember("net_index") || !tap["net_index"].IsUint64() || tap["net_index"].GetUint64() != port.net_index || !tap.HasMember("net")
      || !tap["net"].IsString() || std::string_view(tap["net"].GetString(), tap["net"].GetStringLength()) != port.net || !tap.HasMember("xy_dbu")
      || !tap["xy_dbu"].IsArray() || tap["xy_dbu"].Size() != 2) {
    return {};
  }
  if ((require_endpoints || tap.HasMember("endpoint_key"))
      && (!tap.HasMember("endpoint_key") || !tap["endpoint_key"].IsUint64() || tap["endpoint_key"].GetUint64() != port.endpoint_key)) {
    return {};
  }
  if (require_endpoints
      && (tap.HasMember("copy_source_net") || tap.HasMember("role") != !port.role.empty()
          || (!port.role.empty() && (!tap["role"].IsString() || tap["role"] != port.role.c_str())))) {
    return {};
  }
  const auto& xy = tap["xy_dbu"];
  if (!xy[0].IsNumber() || !xy[1].IsNumber()) {
    return {};
  }
  const double x = xy[0].GetDouble(), y = xy[1].GetDouble();
  const Point point{x, y};
  const auto& b = c.box;
  const bool on_box = ((x == b[0] || x == b[2]) && y >= b[1] && y <= b[3]) || ((y == b[1] || y == b[3]) && x >= b[0] && x <= b[2]);
  if (!std::isfinite(x) || !std::isfinite(y) || (c.perimeter.empty() ? !on_box : c.project_port(point) != point)) {
    return {};
  }
  return point;
}

// The saved-plan check already matched the core, home boxes and complete
// membership. Check every cut in physical net order before changing either
// endpoint. A renamed signal or stale point invalidates the entire interface.
bool restore_learned_ports(Chunk_plan& plan, const rapidjson::Value& record) {
  std::vector<Point> saved;
  for (unsigned i = 0; i < plan.chunks.size(); ++i) {
    const auto& c = plan.chunks[i];
    const auto& home = record["chunks"][i];
    if (!home.HasMember("ports") || !home["ports"].IsArray() || home["ports"].Size() != c.ports.size()) {
      return false;
    }
    for (unsigned j = 0; j < c.ports.size(); ++j) {
      const auto point = saved_point(c, c.ports[j], home["ports"][j], false);
      if (!point) {
        return false;
      }
      saved.push_back(*point);
    }
  }
  auto it = saved.begin();
  for (auto& c : plan.chunks) {
    for (auto& port : c.ports) {
      port.xy = *it++;
    }
  }
  return true;
}

bool same_home(const Fp_chunk& c, const rapidjson::Value& home, const std::vector<Chunk_object>& objects) {
  const auto same_box = [](const Chunk_box& box, const rapidjson::Value& saved) {
    if (!saved.IsArray() || saved.Size() != 4) {
      return false;
    }
    for (unsigned i = 0; i < 4; ++i) {
      if (!saved[i].IsNumber() || saved[i].GetDouble() != box[i]) {
        return false;
      }
    }
    return true;
  };
  if (!home.HasMember("box_dbu") || !same_box(c.box, home["box_dbu"]) || !home.HasMember("members") || !home["members"].IsArray()
      || home["members"].Size() != c.objects.size() || home.HasMember("region_dbu") != !c.region.empty()) {
    return false;
  }
  if (!c.region.empty()) {
    const auto& tiles = home["region_dbu"];
    if (!tiles.IsArray() || tiles.Size() != c.region.size()) {
      return false;
    }
    for (unsigned i = 0; i < c.region.size(); ++i) {
      if (!same_box(c.region[i], tiles[i])) {
        return false;
      }
    }
  }
  std::set<std::tuple<bool, std::string_view, uint64_t>> members;
  for (const auto& m : home["members"].GetArray()) {
    if (!m.IsObject() || !m.HasMember("macro") || !m["macro"].IsBool() || !m.HasMember("id") || !m["id"].IsString() || !m.HasMember("cells")
        || !m["cells"].IsUint64()) {
      return false;
    }
    members.emplace(m["macro"].GetBool(), m["id"].GetString(), m["cells"].GetUint64());
  }
  return std::ranges::all_of(c.objects, [&](int i) { return members.contains({objects[i].macro, objects[i].id, objects[i].cells}); });
}

// A density trial can change some cuts without touching others. Reuse a net
// only if every old and new tap matches, including the external terminal.
// Reject old records without endpoint identities for this partial replay.
size_t retain_compatible_ports(Chunk_plan& plan, const std::vector<Chunk_object>& objects, const std::string& prior, const std::string& design) {
  rapidjson::Document old;
  old.Parse<rapidjson::kParseFullPrecisionFlag>(prior.c_str());
  if (!old.IsObject() || !old.HasMember("class") || old["class"] != chunk_plan_class || !old.HasMember("design") || old["design"] != design.c_str()
      || !old.HasMember("chunks") || !old["chunks"].IsArray()) {
    return 0;
  }
  struct Net {
    size_t degree = 0;
    bool valid = true;
    std::vector<std::pair<Chunk_port*, Point>> contacts;
  };
  std::map<std::string_view, const rapidjson::Value*> homes;
  std::map<size_t, Net> nets;
  for (const auto& home : old["chunks"].GetArray()) {
    if (!home.IsObject() || !home.HasMember("id") || !home["id"].IsString() || !home.HasMember("ports") || !home["ports"].IsArray()
        || !homes.emplace(home["id"].GetString(), &home).second) {
      return 0;
    }
    for (const auto& port : home["ports"].GetArray()) {
      if (!port.IsObject() || !port.HasMember("net_index") || !port["net_index"].IsUint64()) {
        return 0;
      }
      ++nets[port["net_index"].GetUint64()].degree;
    }
  }
  for (auto& c : plan.chunks) {
    std::map<size_t, const rapidjson::Value*> taps;
    if (auto it = homes.find(c.id); it != homes.end() && same_home(c, *it->second, objects)) {
      for (const auto& tap : (*it->second)["ports"].GetArray()) {
        taps.emplace(tap["net_index"].GetUint64(), &tap);
      }
    }
    for (auto& port : c.ports) {
      auto& net = nets[port.net_index];
      const auto it = taps.find(port.net_index);
      if (it != taps.end()) {
        if (const auto point = saved_point(c, port, *it->second, true)) {
          net.contacts.emplace_back(&port, *point);
          continue;
        }
      }
      net.valid = false;
    }
  }
  size_t count = 0;
  for (const auto& [index, net] : nets) {
    if (net.valid && net.degree && net.contacts.size() == net.degree) {
      ++count;
      for (const auto& [port, point] : net.contacts) {
        port->xy = point;
      }
    }
  }
  return count;
}

struct Demand {
  double area = 0;
  Point minimum{};
  std::optional<Chunk_box> fixed{};
  double occupied = 0;  // Hard area requirement, independent of exploratory biases in area.
  double max_aspect = 4;
  Point bank_pitch{};
  size_t bank_count = 0;

  // A regular bank must fit an integral number of padded rows and columns.
  double bank_span(int k, double cross) const {
    if (bank_count < 2 || !bank_pitch[0]) {
      return 0;
    }
    const double slots = std::floor(cross / bank_pitch[k ^ 1]);
    return slots > 0 ? bank_pitch[k] * std::ceil(bank_count / slots) : std::numeric_limits<double>::infinity();
  }
};
void include(Demand& a, const Demand& b) {
  a.area += b.area;
  a.occupied += b.occupied;
  for (int k = 0; k < 2; ++k) {
    a.minimum[k] = std::max(a.minimum[k], b.minimum[k]);
  }
  if (!b.fixed) {
    return;
  }
  if (!a.fixed) {
    a.fixed = b.fixed;
  }
  for (int k = 0; k < 2; ++k) {
    (*a.fixed)[k] = std::min((*a.fixed)[k], (*b.fixed)[k]);
    (*a.fixed)[k + 2] = std::max((*a.fixed)[k + 2], (*b.fixed)[k + 2]);
  }
}
double unit(std::string_view key, uint64_t h) {
  h = livehd::hash_util::fnv1a64(key, h);
  h ^= h >> 33;
  h *= 0xff51afd7ed558ccdULL;
  h ^= h >> 33;
  return double(h >> 11) / 9007199254740992.;
}
enum class Tile_kind { chunks, largest_first, seeds };
// Recursive area-weighted cuts on the row/site lattice. Fixed objects of a home constrain which cuts are legal. Obstacles
// belong to no home: a cut may cross them, and both sides get their share of the area between them.
bool tile_impl(std::vector<int> ids, Chunk_box box, const Point& pitch, const std::vector<Demand>& demand, const std::vector<Point>& centers,
               const Free_area& free, std::vector<Chunk_box>& out, size_t& attempts, Tile_kind kind) {
  if (!attempts) {
    return false;
  }
  --attempts;
  const double room = free.inside(box);
  if (ids.size() == 1) {
    const auto& d = demand[ids[0]];
    if (room + 1e-12 * room < d.occupied || (kind != Tile_kind::seeds && !Chunk_shape{d.max_aspect, d.minimum}.fits(box))) {
      return false;
    }
    for (int k = 0; k < 2; ++k) {
      if (box[k + 2] - box[k] < d.minimum[k] || (d.fixed && ((*d.fixed)[k] < box[k] || (*d.fixed)[k + 2] > box[k + 2]))) {
        return false;
      }
    }
    out[ids[0]] = box;
    return true;
  }
  const int first = box[2] - box[0] >= box[3] - box[1] ? 0 : 1;
  for (int attempt = 0; attempt < 2; ++attempt) {
    int k = first ^ attempt;
    const double cross = box[(k ^ 1) + 2] - box[k ^ 1];
    std::stable_sort(ids.begin(), ids.end(), [&](int i, int j) {
      if (kind == Tile_kind::largest_first && demand[i].area != demand[j].area) {
        return demand[i].area > demand[j].area;
      }
      return centers[i][k] < centers[j][k];
    });
    size_t n = ids.size();
    std::vector<Demand> right(n);
    for (size_t i = n; i-- > 0;) {
      if (i + 1 < n) {
        right[i] = right[i + 1];
      }
      include(right[i], demand[ids[i]]);
      if (kind != Tile_kind::seeds) {
        right[i].minimum[k] = std::max(right[i].minimum[k], demand[ids[i]].bank_span(k, cross));
      }
    }
    Demand left;
    using Cut = std::tuple<double, size_t, double>;
    std::vector<Cut> choices;
    for (size_t i = 1; i < n; ++i) {
      include(left, demand[ids[i - 1]]);
      if (kind != Tile_kind::seeds) {
        left.minimum[k] = std::max(left.minimum[k], demand[ids[i - 1]].bank_span(k, cross));
      }
      const auto& r = right[i];
      if (std::max(left.minimum[k ^ 1], r.minimum[k ^ 1]) > box[(k ^ 1) + 2] - box[k ^ 1]) {
        continue;
      }
      double lo = box[k] + std::max(pitch[k], left.minimum[k]), hi = box[k + 2] - std::max(pitch[k], r.minimum[k]);
      if (kind != Tile_kind::seeds) {
        // A cut across a bundle of m homes can cross at most m short sides.
        // Keep enough span for those homes to split again on the other axis.
        // For a single home these are the exact limits in both directions.
        const double a = demand[ids.front()].max_aspect * i, b = demand[ids.back()].max_aspect * (n - i);
        lo = std::max({lo, box[k] + cross / a, box[k + 2] - cross * b});
        hi = std::min({hi, box[k] + cross * a, box[k + 2] - cross / b});
      }
      lo = std::max(lo, box[k] + free.reach(box, k, left.occupied));
      hi = std::min(hi, box[k + 2] - free.reach(box, k, r.occupied, true));
      if (left.fixed) {
        lo = std::max(lo, (*left.fixed)[k + 2]);
      }
      if (r.fixed) {
        hi = std::min(hi, (*r.fixed)[k]);
      }
      lo = std::ceil((lo - box[k]) / pitch[k] - 1e-9);
      hi = std::floor((hi - box[k]) / pitch[k] + 1e-9);
      if (lo > hi) {
        continue;
      }
      double frac = left.area / (left.area + r.area);
      // Balance object count as well as area to bound recursion for very uneven macros.
      double loss = std::abs(frac - .5);
      if (kind != Tile_kind::largest_first) {
        loss += std::abs(double(i) / double(n) - .5);
      }
      const double share = free.obstacles.empty() ? frac * (box[k + 2] - box[k]) : free.reach(box, k, frac * room);
      const double cut = box[k] + pitch[k] * std::clamp(std::round(share / pitch[k]), lo, hi);
      if (kind == Tile_kind::seeds && !choices.empty()) {
        choices[0] = std::min(choices[0], Cut{loss, i, cut});
      } else {
        choices.emplace_back(loss, i, cut);
      }
    }
    // An admissible first cut can still leave a bank one column short
    // deeper in the tree. Try the next cut under the same work bound.
    std::sort(choices.begin(), choices.end());
    for (const auto& [loss, split, cut] : choices) {
      if (!attempts) {
        return false;
      }
      auto a = box, b = box;
      a[k + 2] = b[k] = cut;
      if (tile_impl({ids.begin(), ids.begin() + split}, a, pitch, demand, centers, free, out, attempts, kind)
          && tile_impl({ids.begin() + split, ids.end()}, b, pitch, demand, centers, free, out, attempts, kind)) {
        return true;
      }
    }
  }
  return false;
}
bool tile(std::vector<int> ids, Chunk_box box, const Point& pitch, const std::vector<Demand>& demand, const std::vector<Point>& centers,
          std::vector<Chunk_box>& out, const Free_area& free, Tile_kind kind = Tile_kind::chunks) {
  size_t attempts = 8 * ids.size() + 64;
  // A lone home inherits the supplied core. Seed boxes inside a home can be any shape.
  if (ids.size() == 1) {
    kind = Tile_kind::seeds;
  }
  if (tile_impl(ids, box, pitch, demand, centers, free, out, attempts, kind)) {
    return true;
  }
  // A large SRAM color in the middle of the centroid order can strand a
  // single neighbor in a thin strip on each side. Keep the same homes and
  // try the large one at an edge, sharing the other strip among the rest.
  if (kind == Tile_kind::chunks && ids.size() > 2) {
    attempts = 8 * ids.size() + 64;
    return tile_impl(std::move(ids), box, pitch, demand, centers, free, out, attempts, Tile_kind::largest_first);
  }
  return false;
}
double padded(const Chunk_object& o, int k) { return (k ? o.height : o.width) + 2 * o.worker_halo[k]; }
Point macro_slot(const Chunk_object& o, Point pitch) {
  Point size{padded(o, 0), padded(o, 1)};
  for (int k : {0, 1}) {
    if (pitch[k] > 0) {
      size[k] = pitch[k] * std::ceil(size[k] / pitch[k]);
    }
  }
  return size;
}
double footprint(const Chunk_object& o, Point pitch) {
  if (!o.macro || (!o.worker_halo[0] && !o.worker_halo[1])) {
    return o.area;
  }
  const auto slot = macro_slot(o, pitch);
  return slot[0] * slot[1];
}
struct Shelf {
  double used, height;
  std::vector<int> ids;
};
std::vector<Shelf> shelves(std::vector<int> ids, int x, double w, double h, const auto& extent, std::vector<int>* leftover = nullptr) {
  const int y = 1 - x;
  std::vector<Shelf> rows;
  std::stable_sort(ids.begin(), ids.end(), [&](int a, int b) { return std::pair{extent(a, y), extent(a, x)} > std::pair{extent(b, y), extent(b, x)}; });
  for (int i : ids) {
    const double dx = extent(i, x), dy = extent(i, y);
    auto best = rows.end();
    for (auto r = rows.begin(); r != rows.end(); ++r) {
      if (dx <= w - r->used && dy <= r->height && (best == rows.end() || r->used > best->used)) {
        best = r;
      }
    }
    if (best == rows.end()) {
      if (dx > w || dy > h) {
        if (leftover) {
          leftover->push_back(i);
          continue;
        }
        return {};
      }
      rows.push_back({0, dy, {}});
      h -= dy;
      best = std::prev(rows.end());
    }
    best->used += dx;
    best->ids.push_back(i);
  }
  return rows;
}
double shelf_height(const std::vector<Shelf>& rows) {
  return std::accumulate(rows.begin(), rows.end(), 0., [](double h, const auto& r) { return h + r.height; });
}

// A rectangle with enough total area can still be a column short for a
// regular bank. For mixed masters the grid of one master is not a bound.
bool banks_fit(const std::vector<Fp_chunk>& chunks, const std::vector<Chunk_object>& objects, const std::vector<Chunk_box>& boxes, Point pitch) {
  for (size_t j = 0; j < chunks.size(); ++j) {
    Point body{};
    size_t count = 0;
    for (int i : chunks[j].objects) {
      const auto& o = objects[i];
      if (!o.macro) {
        continue;
      }
      const Point size = macro_slot(o, pitch);
      if (count && body != size) {
        count = 0;
        break;
      }
      body = size;
      ++count;
    }
    const auto& box = boxes[j];
    if (count > 1 && count > std::floor((box[2] - box[0]) / body[0]) * std::floor((box[3] - box[1]) / body[1])) {
      return false;
    }
  }
  return true;
}
// A fine cut can leave tall banks next to very small logic colors. Try strips
// along either axis, giving each home enough columns for its padded macros
// and widening it as needed for its logic. The membership stays unchanged.
bool tile_shelves(const std::vector<int>& ids, const Chunk_box& core, Point pitch, const std::vector<Demand>& demand, const std::vector<Fp_chunk>& chunks,
                  const std::vector<Chunk_object>& objects, std::vector<Chunk_box>& boxes) {
  const auto up = [&](double v, int k) { return pitch[k] * std::ceil(v / pitch[k]); };
  const auto body = [&](int i, int k) {
    const auto& o = objects[i];
    return up(padded(o, k), k);
  };
  Point minimum{};
  std::vector<std::vector<int>> macros(chunks.size());
  for (int j : ids) {
    if (demand[j].fixed) {
      return false;
    }
    for (int k : {0, 1}) {
      minimum[k] = std::max(minimum[k], up(demand[j].minimum[k], k));
    }
    for (int i : chunks[j].objects) {
      if (objects[i].macro) {
        macros[j].push_back(i);
      }
    }
  }
  std::vector<Point> size(chunks.size());
  for (int x : {0, 1}) {
    const int y = 1 - x;
    const double w = core[x + 2] - core[x], h = core[y + 2] - core[y];
    const auto bands = std::min<double>(std::ceil(std::sqrt(ids.size()) * std::sqrt(h / w)), std::floor(h / minimum[y]));
    if (bands < 1) {
      continue;
    }
    const auto width = [&](int j, double height) {
      const auto& d = demand[j];
      const auto cols = shelves(macros[j], y, height, w, body);
      if (height < d.minimum[y] || (cols.empty() && !macros[j].empty())) {
        return std::numeric_limits<double>::infinity();
      }
      return std::max(shelf_height(cols), up(std::max(d.minimum[x], d.occupied / height), x));
    };
    const double band_height = pitch[y] * std::floor(h / pitch[y] / bands);
    for (int j : ids) {
      size[j][x] = width(j, band_height);
      size[j][y] = band_height;
    }
    auto rows = shelves(ids, x, w, h, [&](int j, int k) { return size[j][k]; });
    // When uniform rows waste a partial bank in every strip, keep neighbors
    // from the cut together. Find each strip's minimum height on the grid.
    const size_t columns = std::ceil(ids.size() / bands);
    for (size_t step : {columns, columns + 1, std::max<size_t>(1, columns - 1)}) {
      if (!rows.empty()) {
        break;
      }
      for (size_t end = ids.size(); end;) {
        auto& row = rows.emplace_back();
        const auto begin = end - std::min(end, step);
        row.ids.assign(ids.begin() + begin, ids.begin() + end);
        end = begin;
        const auto measure = [&](double height) {
          double span = 0;
          for (int j : row.ids) {
            size[j][x] = width(j, height);
            span += size[j][x];
          }
          return span;
        };
        int64_t lo = 0, hi = std::floor(h / pitch[y]);
        while (lo + 1 < hi) {
          const auto mid = std::midpoint(lo, hi);
          if (measure(mid * pitch[y]) <= w) {
            hi = mid;
          } else {
            lo = mid;
          }
        }
        row.height = hi * pitch[y];
        row.used = measure(row.height);
        if (row.used > w || shelf_height(rows) > h) {
          rows.clear();
          break;
        }
      }
    }
    if (rows.empty()) {
      continue;
    }
    const auto stretch = [&](double offset, double used, int k) {
      const double extra = core[k + 2] - core[k] - used;
      return core[k] + offset + pitch[k] * std::round(extra / pitch[k] * (offset / used));
    };
    std::vector<Chunk_box> trial(boxes.size());
    const double height = shelf_height(rows);
    double bottom = 0;
    for (const auto& r : rows) {
      double left = 0;
      for (int j : r.ids) {
        auto& b = trial[j];
        b[x] = stretch(left, r.used, x);
        b[y] = stretch(bottom, height, y);
        left += size[j][x];
        b[x + 2] = stretch(left, r.used, x);
        b[y + 2] = stretch(bottom + r.height, height, y);
      }
      bottom += r.height;
    }
    if (ids.size() == 1 || (std::ranges::all_of(ids, [&](int j) { return chunks[j].shape.fits(trial[j]); }) && banks_fit(chunks, objects, trial, pitch))) {
      boxes.swap(trial);
      return true;
    }
  }
  return false;
}
// Logic can occupy disconnected whitespace; each hard macro needs one contiguous
// footprint. A failed guillotine cut must not put every SRAM at the same center.
// Use exactly the same packing test for a trial region and for its committed seeds.
bool pack_slots(const std::vector<int>& members, const std::vector<Chunk_object>& objects, Point pitch, std::vector<Chunk_box> tiles,
                std::vector<Chunk_box>* seeds, double phase_room = 0) {
  std::vector<int> macros;
  bool fixed = false;
  for (int i : members) {
    if (objects[i].macro) {
      if (objects[i].fixed) {
        fixed = true;
        continue;
      }
      macros.push_back(i);
    }
  }
  if (macros.empty()) {
    return true;
  }
  if (fixed) {
    return false;
  }
  std::stable_sort(tiles.begin(), tiles.end(), [](const auto& a, const auto& b) { return (a[2] - a[0]) * (a[3] - a[1]) > (b[2] - b[0]) * (b[3] - b[1]); });
  const auto extent = [&](int i, int k) { return macro_slot(objects[i], pitch)[k]; };
  for (int x : {0, 1}) {
    const int y = 1 - x;
    auto pending = macros;
    for (const auto& tile : tiles) {
      const double w = tile[x + 2] - tile[x], h = tile[y + 2] - tile[y];
      std::vector<int> left_over;
      // An exactly full strip cannot slide to the pin alignment phase.
      // Keep one track of travel across the strip, without inflating each
      // memory's halo or changing the area charged to the color.
      const auto rows = shelves(std::move(pending), x, w - phase_room, h - phase_room, extent, &left_over);
      pending = std::move(left_over);
      if (seeds) {
        const double used = shelf_height(rows);
        const double gap_y = pitch[y] * std::floor((h - used) / (pitch[y] * (rows.size() + 1)));
        double bottom = tile[y] + gap_y;
        for (const auto& r : rows) {
          const double gap_x = pitch[x] * std::floor((w - r.used) / (pitch[x] * (r.ids.size() + 1)));
          double left = tile[x] + gap_x;
          for (int i : r.ids) {
            auto& b = (*seeds)[i];
            b[x] = left;
            b[y] = bottom;
            b[x + 2] = left + extent(i, x);
            b[y + 2] = bottom + extent(i, y);
            left = b[x + 2] + gap_x;
          }
          bottom += r.height + gap_y;
        }
      }
      if (pending.empty()) {
        return true;
      }
    }
  }
  return false;
}
bool seed_dense_home(const Fp_chunk& c, const std::vector<Chunk_object>& objects, Point pitch, std::vector<Chunk_box>& seeds) {
  for (int i : c.objects) {
    seeds[i] = objects[i].fixed.value_or(c.box);
  }
  return pack_slots(c.objects, objects, pitch, {c.box}, &seeds);
}
struct Guidance {
  std::map<std::pair<std::string, std::string>, double> values;
  std::set<std::pair<std::string, std::string>> used;
  double get(const std::string& kind, const std::string& id, double fallback) {
    auto key = std::pair{kind, id};
    if (auto it = values.find(key); it != values.end()) {
      used.insert(key);
      return it->second;
    }
    return fallback;
  }
};
Guidance read_guidance(const metadata::Bundle* bundle, const std::string& design) {
  Guidance g;
  if (bundle) {
    for (auto* r : bundle->select(chunk_guidance_class, design)) {
      if (!r->HasMember("targets")
          && (r->HasMember("implementations") || r->HasMember("geometry") || r->HasMember("topology") || r->HasMember("interface_copies"))) {
        continue;
      }
      if (!r->HasMember("targets") || !(*r)["targets"].IsArray()) {
        throw std::invalid_argument("chunk guidance needs a targets array");
      }
      for (const auto& t : (*r)["targets"].GetArray()) {
        if (!t.IsObject() || !t.HasMember("kind") || !t["kind"].IsString() || !t.HasMember("selector") || !t["selector"].IsString() || !t.HasMember("density")
            || !t["density"].IsNumber()) {
          throw std::invalid_argument("invalid chunk density target");
        }
        std::string kind = t["kind"].GetString();
        double d = t["density"].GetDouble();
        if (!(d > 0 && d <= 1) || (kind != "color" && kind != "chunk" && kind != "partition" && kind != "template_color")) {
          throw std::invalid_argument("invalid chunk guidance kind or density");
        }
        if (!g.values.emplace(std::pair{kind, std::string(t["selector"].GetString())}, d).second) {
          throw std::invalid_argument("duplicate chunk density selector");
        }
      }
    }
  }
  return g;
}
Memory_counts features(const Chunk_object& o) {
  return o.macro ? Memory_counts{0, o.cells, 0, o.pins + o.nets} : Memory_counts{o.cells, 0, o.pins + o.nets, 0};
}
bool logic_color(const Chunk_object& o) { return !o.macro && o.id != "__ties"; }
uint64_t add_bytes(uint64_t a, uint64_t b) { return UINT64_MAX - a < b ? UINT64_MAX : a + b; }
// Independent SRAM colors can be slices of one memory. Prefer keeping the
// smallest shared instance together when the slices also share signal nets.
// This is a placement preference. A tighter worker or a finer cut can still
// split the bank along its original color boundaries.
void group_memory_slices(std::vector<int>& root, const std::vector<int>& ids, const std::vector<Chunk_object>& objects, const auto& edges,
                         const std::vector<std::vector<int>>& color_members, const std::vector<uint64_t>& costs, int count, uint64_t limit, Point pitch) {
  std::map<std::string_view, std::vector<int>> scopes;
  double total = 0;
  for (int i : ids) {
    total += footprint(objects[i], pitch);
    const auto& o = objects[i];
    if (!o.macro || o.color_id.empty() || o.fixed || color_members[i].size() != 1) {
      continue;
    }
    std::string_view path(o.id);
    for (auto dot = path.rfind('.'); dot != path.npos; dot = path.rfind('.')) {
      path = path.substr(0, dot);
      scopes[path].push_back(i);
    }
  }
  // In lexical order a nested scope supersedes its parent.
  std::vector<const std::vector<int>*> sibling(objects.size());
  for (const auto& [path, bank] : scopes) {
    if (bank.size() > 1) {
      for (int i : bank) {
        sibling[i] = &bank;
      }
    }
  }
  // A shared clock alone is insufficient evidence of a bank.
  std::vector<size_t> shared(objects.size()), incidence(objects.size());
  for (const auto& e : edges) {
    for (int i : e.nodes) {
      if (const auto* bank = sibling[i]; bank && ++incidence[bank->front()] == bank->size()) {
        ++shared[bank->front()];
      }
    }
    for (int i : e.nodes) {
      if (sibling[i]) {
        incidence[sibling[i]->front()] = 0;
      }
    }
  }
  for (const auto& [path, bank] : scopes) {
    const int first = bank.front();
    if (shared[first] < 2 || !std::ranges::all_of(bank, [&](int i) { return sibling[i] == &bank; })) {
      continue;
    }
    uint64_t bytes = 0;
    double area = 0;
    for (int i : bank) {
      bytes = add_bytes(bytes, costs[i]);
      area += footprint(objects[i], pitch);
    }
    if (bytes <= limit && area <= total / count) {
      for (int i : bank) {
        root[i] = first;
      }
    }
  }
}
std::string qualified(const std::string& scope, const std::string& name) { return std::to_string(scope.size()) + ":" + scope + name; }
struct Packed {
  std::vector<std::string> scope;
  std::map<std::string, Chunk_box> boxes;
};
std::string packed_scope(const std::vector<int>& ids, const std::vector<Chunk_object>& objects) {
  const auto i = *std::min_element(ids.begin(), ids.end(),
                                   [&](int a, int b) { return std::tie(objects[a].macro, objects[a].id) < std::tie(objects[b].macro, objects[b].id); });
  return "@joined:" + qualified(objects[i].macro ? "macro" : "color", objects[i].id);
}
// Keep the sibling cuts until the requested worker count is known. Joining
// whole scopes preserves every memory's association with its local logic.
void join_scopes(std::vector<Fp_chunk>& homes, const std::vector<Chunk_object>& objects, const auto& edges, size_t wanted, uint64_t capacity) {
  std::vector<size_t> owner(objects.size());
  while (homes.size() > wanted) {
    uint64_t total = 0;
    size_t a = 0, b = 1;
    for (size_t j = 0; j < homes.size(); ++j) {
      for (int i : homes[j].objects) {
        owner[i] = j;
      }
      total = add_bytes(total, homes[j].bytes);
      if (j > 1 && homes[j].bytes < homes[b].bytes) {
        b = j;
      }
      if (homes[b].bytes < homes[a].bytes) {
        std::swap(a, b);
      }
    }
    auto combined = [&](size_t i, size_t j) { return add_bytes(homes[i].bytes, homes[j].bytes); };
    if (combined(a, b) > capacity) {
      break;  // No two homes fit together in a worker.
    }
    // The same 10% balance tolerance as a cut lets connectivity break near ties.
    const auto goal = std::max(combined(a, b), total / wanted);
    const auto limit = std::min(capacity, add_bytes(goal, goal / 10));
    // Count only nets that would disappear from the boundary in this merge.
    std::map<std::pair<size_t, size_t>, size_t> saved;
    size_t best = 0;
    for (const auto& e : edges) {
      if (e.terminal || e.nodes.size() < 2) {
        continue;
      }
      const size_t i = owner[e.nodes.front()];
      size_t j = i;
      for (int node : e.nodes) {
        const size_t h = owner[node];
        if (h != i && h != j && j != i) {
          j = i;
          break;
        }
        if (h != i) {
          j = h;
        }
      }
      if (i == j || combined(i, j) > limit) {
        continue;
      }
      const auto score = ++saved[std::minmax(i, j)];
      if (score > best || (score == best && combined(i, j) < combined(a, b))) {
        best = score;
        a = i;
        b = j;
      }
    }
    if (a > b) {
      std::swap(a, b);
    }
    auto& joined = homes[a];
    joined.bytes = combined(a, b);
    joined.objects.insert(joined.objects.end(), homes[b].objects.begin(), homes[b].objects.end());
    joined.id = joined.partition = qualified(packed_scope(joined.objects, objects), "0");
    homes.erase(homes.begin() + b);
  }
}
// The island tiling is a geometric scaffold. Remove every affordable full-edge
// seam we can, leaving repeated templates and indivisible oversized colors intact.
Packed pack_islands(const Chunk_plan& fine, const std::vector<Chunk_object>& objects) {
  auto parts = fine.chunks;
  for (size_t before = 0; before != parts.size();) {
    before = parts.size();
    for (int k : {0, 1}) {
      const int t = k ^ 1;
      std::sort(parts.begin(), parts.end(),
                [&](const auto& a, const auto& b) { return std::tie(a.box[t], a.box[t + 2], a.box[k]) < std::tie(b.box[t], b.box[t + 2], b.box[k]); });
      std::vector<Fp_chunk> next;
      for (auto& b : parts) {
        if (!next.empty()) {
          auto& a = next.back();
          if (a.partition == a.id && b.partition == b.id && a.box[t] == b.box[t] && a.box[t + 2] == b.box[t + 2] && a.box[k + 2] == b.box[k]
              && a.bytes <= fine.budget && b.bytes - fine.predictor.baseline <= fine.budget - a.bytes) {
            a.box[k + 2] = b.box[k + 2];
            a.bytes += b.bytes - fine.predictor.baseline;
            a.objects.insert(a.objects.end(), b.objects.begin(), b.objects.end());
            continue;
          }
        }
        next.push_back(std::move(b));
      }
      parts = std::move(next);
    }
  }
  Packed result;
  result.scope.resize(objects.size());
  for (const auto& c : parts) {
    std::string id = c.id;
    if (c.id == c.partition) {
      auto s = packed_scope(c.objects, objects);
      for (int i : c.objects) {
        result.scope[i] = s;
      }
      id = qualified(s, "0");
    }
    result.boxes.emplace(id, c.box);
  }
  return result;
}
}  // namespace
int Chunk_model::cell(std::string id, std::string instance, std::string module, bool macro, double w, double h, std::optional<Chunk_box> fixed) {
  auto [it, added] = index.try_emplace({macro, id}, static_cast<int>(objects.size()));
  if (added) {
    auto local = !instance.empty() && id.starts_with(instance + ".") ? id.substr(instance.size() + 1) : id;
    objects.push_back({std::move(id), std::move(instance), std::move(module), std::move(local), macro});
  }
  add_member(it->second, w, h, fixed);
  return it->second;
}
int Chunk_model::add_summary(Chunk_object o) {
  if (!o.cells || o.id.empty() || !(o.width > 0 && o.height > 0 && o.area >= o.width * o.height) || !std::isfinite(o.area) || (o.macro && o.cells != 1)) {
    throw std::invalid_argument("invalid fp_plan object summary");
  }
  if (!index.emplace(std::pair{o.macro, o.id}, objects.size()).second) {
    throw std::invalid_argument("duplicate fp_plan object summary");
  }
  if (!o.macro) {
    o.fixed.reset();
  }
  o.local = !o.instance.empty() && o.id.starts_with(o.instance + ".") ? o.id.substr(o.instance.size() + 1) : o.id;
  objects.push_back(std::move(o));
  return objects.size() - 1;
}
void Chunk_model::add_member(int object, double w, double h, std::optional<Chunk_box> fixed) {
  auto& o = objects[object];
  ++o.cells;
  o.width = std::max(w, o.width);
  o.height = std::max(h, o.height);
  o.area += w * h;
  // A few fixed tap/tie cells can span the die. They are obstacles at their actual positions,
  // not an envelope around all movable cells sharing their synthesis color.
  if (o.macro && fixed) {
    Demand d{0, {}, o.fixed};
    include(d, {0, {}, fixed});
    o.fixed = d.fixed;
  }
}
void Chunk_model::net(std::vector<int>& pins, bool place, std::optional<Point> terminal, std::string_view name, std::optional<Chunk_box> terminal_bounds,
                      bool routed) {
  const size_t ordinal = net_count++;
  for (int p : pins) {
    ++objects.at(p).pins;
  }
  std::sort(pins.begin(), pins.end());
  pins.erase(std::unique(pins.begin(), pins.end()), pins.end());
  for (int p : pins) {
    ++objects[p].nets;
  }
  if (place && !pins.empty() && pins.size() <= 1000 && (pins.size() > 1 || terminal)) {
    edges.push_back({pins, terminal, std::string(name), ordinal, terminal_bounds});
  } else if (routed && pins.size() > 1) {
    ++routing_only[pins];
  }
}
std::map<std::vector<int>, unsigned> Chunk_model::shared_nets(bool include_routing) const {
  std::map<std::vector<int>, unsigned> result;
  if (include_routing) {
    result = routing_only;
  }
  for (const auto& edge : edges) {
    if (edge.nodes.size() > 1) {
      ++result[edge.nodes];
    }
  }
  return result;
}
// Grow each capacity cut toward the unassigned object sharing the most two-object nets.
// Each net adds two incidences regardless of how many physical pins it contains.
// The existing hierarchy order resolves ties and seeds disconnected components.
static void order_connected(std::vector<int>& ids, uint64_t capacity, const auto& edges, const std::vector<int>& leader, const std::vector<uint64_t>& costs) {
  const auto order = ids;
  std::vector<size_t> rank(leader.size(), order.size());
  for (size_t i = 0; i < order.size(); ++i) {
    rank[order[i]] = i;
  }
  std::vector<std::map<size_t, size_t>> neighbors(order.size());
  for (const auto& edge : edges) {
    if (edge.nodes.size() == 2) {
      const auto a = rank[leader[edge.nodes[0]]], b = rank[leader[edge.nodes[1]]];
      if (a == b || a == order.size() || b == order.size()) {
        continue;  // A crossing net cannot join two objects inside this scope.
      }
      ++neighbors[a][b];
      ++neighbors[b][a];
    }
  }
  std::vector<bool> used(order.size());
  std::vector<size_t> affinity(order.size());
  std::set<std::pair<size_t, size_t>> frontier;  // strongest affinity first, then lowest rank
  size_t first = 0;
  uint64_t load = 0;
  const auto priority = [](size_t weight, size_t i) { return std::pair{std::numeric_limits<size_t>::max() - weight, i}; };
  for (auto& id : ids) {
    while (used[first]) {
      ++first;
    }
    const size_t pick = frontier.empty() ? first : frontier.begin()->second;
    id = order[pick];
    used[pick] = true;
    const auto cost = costs[id];
    if (load && (load >= capacity || cost > capacity - load)) {
      for (const auto& entry : frontier) {
        affinity[entry.second] = 0;
      }
      frontier.clear();
      load = 0;
    }
    load = add_bytes(load, cost);
    frontier.erase(priority(affinity[pick], pick));
    for (const auto& [i, weight] : neighbors[pick]) {
      if (!used[i]) {
        frontier.erase(priority(affinity[i], i));
        affinity[i] += weight;
        frontier.insert(priority(affinity[i], i));
      }
    }
  }
}
Chunk_plan Chunk_model::plan(Chunk_box core, double site, double row, uint64_t budget, double density, const metadata::Bundle* input, const std::string& design,
                             const Chunk_predictor& predictor) const {
  // Replay an explicit floorplan using the sizing decision captured when it was
  // made. New observations (including the result of that very run) guide fresh
  // exploration, not an implicit repartition of saved collateral. The topology,
  // frame, membership and guidance must still match the saved fingerprint.
  if (input && !predictor.context.empty()) {
    auto records = input->select(chunk_plan_class, design);
    if (records.size() == 1) {
      const auto& r = *records[0];
      if (r.HasMember("budget_bytes") && r["budget_bytes"].IsUint64() && r["budget_bytes"].GetUint64() == budget && r.HasMember("memory_prediction")
          && r["memory_prediction"].IsObject()) {
        const auto& m = r["memory_prediction"];
        auto array4 = [&](const char* key) { return m.HasMember(key) && m[key].IsArray() && m[key].Size() == 4; };
        if (m.HasMember("context") && m["context"].IsString() && predictor.context == m["context"].GetString() && m.HasMember("samples")
            && m["samples"].IsUint() && m.HasMember("baseline_bytes") && m["baseline_bytes"].IsUint64() && m.HasMember("extrapolating")
            && m["extrapolating"].IsBool() && array4("bytes_per_unit") && array4("counts") && array4("observed_max_counts")) {
          Chunk_predictor saved;
          saved.context = predictor.context;
          saved.samples = m["samples"].GetUint();
          saved.baseline = m["baseline_bytes"].GetUint64();
          Memory_counts original{};
          for (unsigned j = 0; j < 4; ++j) {
            auto& cost = m["bytes_per_unit"][j];
            if (!cost.IsNumber() || !std::isfinite(cost.GetDouble()) || cost.GetDouble() < 0 || !m["counts"][j].IsUint64()
                || !m["observed_max_counts"][j].IsUint64()) {
              throw std::invalid_argument("invalid saved fp_plan memory prediction");
            }
            saved.rate[j] = cost.GetDouble();
            original[j] = m["counts"][j].GetUint64();
            saved.observed_max[j] = m["observed_max_counts"][j].GetUint64();
          }
          if (!m["extrapolating"].GetBool()) {
            saved.observed.push_back(original);
          }
          if (auto replay = plan_with(core, site, row, budget, density, input, design, saved, true)) {
            return std::move(*replay);
          }
        }
      }
    }
  }
  return std::move(*plan_with(core, site, row, budget, density, input, design, predictor, false));
}
std::optional<Chunk_plan> Chunk_model::plan_with(Chunk_box core, double site, double row, uint64_t budget, double density, const metadata::Bundle* input,
                                                 const std::string& design, const Chunk_predictor& initial, bool only_saved) const {
  if (!(density > 0 && density <= 1 && site > 0 && row > 0 && core[2] > core[0] && core[3] > core[1]) || objects.empty()) {
    throw std::invalid_argument("invalid fp_plan frame, density or empty design");
  }
  const auto all_edits = read_chunk_edits(input, design);
  // The latest depth replaces the previous one for the same physical seam. Keeping
  // the original intent history lets undo restore the prior profile.
  std::map<std::pair<std::string, std::string>, const Chunk_edit*> steps;
  std::map<std::string, std::vector<Chunk_box>> regions;
  for (const auto& edit : all_edits) {
    for (const auto& [home, tiles] : edit.regions) {
      regions[home] = tiles;
    }
    if (!edit.step.empty()) {
      steps[std::minmax(edit.step, edit.peer)] = &edit;
    }
  }
  auto edits = all_edits;
  std::erase_if(edits, [](const auto& op) { return !op.step.empty() || !op.regions.empty(); });
  const auto home_edits = read_home_edits(input, design);
  const auto copies = read_interface_copies(input, design);
  // A user-supplied plan is authoritative. An accepted lesson needs its
  // effective targets to validate the key even on ordinary geometry replay.
  bool trial_density = !learned_density.empty();
  if (trial_density && input && !replay_learned_ports) {
    for (const auto* saved : input->select(chunk_plan_class, design)) {
      trial_density = saved->HasMember("chunks") && (*saved)["chunks"].IsArray() && std::ranges::any_of((*saved)["chunks"].GetArray(), [](const auto& c) {
                        return c.IsObject() && c.HasMember("density_source") && c["density_source"] == "learned";
                      });
    }
  }
  Memory_counts counts{};
  double logic_area = 0, macro_area = 0;
  for (const auto& o : objects) {
    const auto f = features(o);
    for (size_t i = 0; i < counts.size(); ++i) {
      counts[i] += f[i];
    }
    (o.macro ? macro_area : logic_area) += o.area;
  }
  auto predictor = initial;
  if (!only_saved) {
    const double sites = (core[2] - core[0]) / site * ((core[3] - core[1]) / row);
    predictor.account_for_route(counts, sites, macro_area / std::max(1., macro_area + logic_area));
  }
  const auto estimate = [&](const Chunk_object& o) { return predictor.variable(features(o)); };
  uint64_t whole = predictor.baseline;
  for (const auto& o : objects) {
    whole = add_bytes(whole, estimate(o));
  }
  const uint64_t capacity = budget > predictor.baseline ? budget - predictor.baseline : 0;
  const bool memory_split = budget && capacity && whole > budget;
  // A physical macro keeps its own geometry, even if synthesis grouped it
  // with logic or other macros. Use one vertex for that color in every cut.
  std::vector<int> leader(objects.size());
  std::iota(leader.begin(), leader.end(), 0);
  std::map<std::string_view, int> owners;
  for (size_t i = 0; i < objects.size(); ++i) {
    if (logic_color(objects[i])) {
      owners.emplace(objects[i].id, i);
    }
  }
  std::vector<std::vector<int>> color_members(objects.size());
  std::vector<uint64_t> costs(objects.size());
  for (size_t i = 0; i < objects.size(); ++i) {
    const auto& o = objects[i];
    if (o.macro && !o.color_id.empty() && !obstacle(o)) {
      leader[i] = owners.try_emplace(o.color_id, i).first->second;
    }
    color_members[leader[i]].push_back(i);
    costs[leader[i]] = add_bytes(costs[leader[i]], estimate(o));
  }
  const auto supplies_color = [&](int i) { return leader[i] == i && (logic_color(objects[i]) || (!objects[i].color_id.empty() && !obstacle(objects[i]))); };
  Chunk_family_summary family_summary;
  const auto family_scopes = (pack_scopes || repeated_scopes || auto_scopes) ? repeated_chunk_scopes(objects, family_summary) : std::vector<std::string>{};
  // Keep the comparison against one home when memory allows it. An oversized
  // design starts with its siblings separated, subdividing only those that need it.
  const int colors = owners.size();
  const int requested = std::min(target_homes, std::max(1, colors));
  const bool split = memory_split || requested > 1;
  const bool select_family = (repeated_scopes || (auto_scopes && split)) && (requested != 1 || memory_split) && (!budget || capacity) && !family_scopes.empty();
  const bool single = !select_family && !split;
  // The position of a fixed macro is a fact that no home can follow. It is an obstacle for every home and an end of its
  // nets; it joins the home around it when the walls are known. An exported job places its own memories again, so those
  // are members like the movable macros.
  std::vector<int> obstacles;
  Free_area free;
  for (size_t i = 0; i < objects.size(); ++i) {
    if (obstacle(objects[i])) {
      obstacles.push_back(i);
      free.obstacles.push_back(*objects[i].fixed);
    }
  }
  const auto is_obstacle = [&](int i) { return std::ranges::binary_search(obstacles, i); };
  // Geometry authored by the user already has a topology. Build an adaptive
  // mosaic only for automatic plans whose colors and macros can all move.
  const auto guidance = read_guidance(input, design);
  const bool automatic = flop_span_dbu > 0 && !shape_rank && !edges.empty() && connectivity && all_edits.empty() && home_edits.empty() && copies.empty()
                         && std::ranges::none_of(objects, [](const auto& o) { return o.fixed.has_value(); })
                         && std::ranges::none_of(guidance.values, [](const auto& e) { return e.first.first == "chunk" || e.first.first == "partition"; })
                         && read_template_rules(input, design).empty();
  using Homes = std::vector<std::vector<int>>;
  // With `cut_homes` the core is cut first and the movable objects follow; `saved_homes` holds their homes in a saved plan.
  auto solve = [&](int wanted, bool macro_islands, const Packed* packed = nullptr, bool scaffold = false, bool exact_only = false, int cut_homes = 0,
                   const Homes* saved_homes = nullptr) -> std::optional<Chunk_plan> {
    auto hints = guidance;
    Chunk_plan p;
    p.pitch = {site, row};
    p.repeated_family = family_summary;
    p.predictor = predictor;
    p.counts = counts;
    p.macro_islands = macro_islands;
    p.core_cut = cut_homes > 0;
    p.budget = budget;
    const auto n = objects.size();
    const bool use_family = automatic ? !family_scopes.empty() : select_family && !macro_islands && !p.core_cut;
    const bool pack_hierarchy = (pack_scopes || auto_scopes || requested) && !single && !macro_islands && !use_family;
    p.seeds.resize(n);
    p.density.resize(n);
    p.density_source.resize(n);
    p.home.resize(n);
    std::vector<Point> centers(n), anchors(n);
    std::vector<Demand> demands(n);
    std::map<std::string, std::vector<int>> scopes;
    for (size_t i = 0; i < n; ++i) {
      const auto& o = objects[i];
      const auto scope = packed && !packed->scope[i].empty()              ? packed->scope[i]
                         : macro_islands && o.macro && o.instance.empty() ? "@physical:" + o.id
                                                                          : o.instance;
      if (!p.core_cut && leader[i] == int(i)) {
        scopes[use_family ? family_scopes[i] : (single || pack_hierarchy) ? "" : scope].push_back(i);
      }
      const double inherited = o.module.empty() ? density : hints.get("template_color", qualified(o.module, o.local), density);
      p.density[i] = o.macro ? 1 : hints.get("color", o.id, inherited);
      p.density_source[i] = o.macro                                                                   ? "footprint"
                            : hints.values.contains({"color", o.id})                                  ? "color"
                            : hints.values.contains({"template_color", qualified(o.module, o.local)}) ? "template_color"
                                                                                                      : "design";
      demands[i] = {
          o.area / p.density[i], {o.width, o.height},
             o.fixed
      };
      for (int k = 0; k < 2; ++k) {
        anchors[i][k] = o.fixed ? ((*o.fixed)[k] + (*o.fixed)[k + 2]) / 2 : core[k] + (core[k + 2] - core[k]) * unit(o.id, k ? 15485863 : 32452843);
      }
    }
    // A trivial wrapper has little internal layout to reuse. Absorb it into the root cut
    // unless its family is a significant repeated array. Preserve all original color IDs.
    std::map<std::string, size_t> family_cells;
    size_t total_cells = 0;
    for (const auto& o : objects) {
      family_cells[o.module] += o.cells;
      total_cells += o.cells;
    }
    std::vector<int> glue;
    for (auto it = scopes.begin(); it != scopes.end();) {
      const auto& ids = it->second;
      const auto& o = objects[ids.front()];
      if (!use_family && !it->first.empty() && (!packed || packed->scope[ids.front()].empty()) && ids.size() == 1 && !o.macro
          && (o.cells == 1 || (o.cells <= 16 && family_cells[o.module] <= total_cells / 100))) {
        glue.push_back(ids.front());
        it = scopes.erase(it);
      } else {
        ++it;
      }
    }
    if (!glue.empty()) {
      auto& root = scopes[""];
      root.insert(root.end(), glue.begin(), glue.end());
    }
    // An otherwise empty root containing only generated ties is not
    // a color. Fold it into the lightest sibling before counting homes.
    if (auto root = scopes.find(""); use_family && root != scopes.end() && scopes.size() > 1 && std::ranges::none_of(root->second, supplies_color)) {
      const auto bytes = [&](const auto& scope) {
        return std::accumulate(scope.second.begin(), scope.second.end(), uint64_t{}, [&](uint64_t sum, int i) { return add_bytes(sum, costs[i]); });
      };
      auto light = std::ranges::min_element(std::next(root), scopes.end(), std::less<>{}, bytes);
      if (!budget || add_bytes(bytes(*light), bytes(*root)) <= capacity) {
        light->second.insert(light->second.end(), root->second.begin(), root->second.end());
        scopes.erase(root);
      }
    }
    // Give a split instance a shared starting neighborhood. Independent random anchors
    // per color scatter the pieces of a core across the chip before relaxation even
    // begins. Work from the first differing scope component; a common top prefix
    // carries no placement information. These are soft seeds, never fences.
    if ((!single || automatic) && !macro_islands && scopes.size() > 1) {
      auto first = scopes.upper_bound("");
      if (first != scopes.end() && first->first != scopes.rbegin()->first) {
        const std::string& lo = first->first;
        const std::string& hi = scopes.rbegin()->first;
        size_t skip = 0;
        for (size_t k = 0; k < std::min(lo.size(), hi.size()) && lo[k] == hi[k]; ++k) {
          if (lo[k] == '.') {
            skip = k + 1;
          }
        }
        for (auto it = first; it != scopes.end(); ++it) {
          const std::string_view scope = it->first;
          Point center{.5, .5};
          double span = 1.;
          for (size_t k = skip; k < scope.size();) {
            const auto dot = scope.find('.', k);
            const auto prefix = scope.substr(0, dot);
            for (int axis = 0; axis < 2; ++axis) {
              center[axis] += .72 * span * (unit(prefix, axis ? 15485863 : 32452843) - .5);
            }
            span *= .28;
            if (dot == std::string_view::npos) {
              break;
            }
            k = dot + 1;
          }
          for (int i : it->second) {
            if (demands[i].fixed) {
              continue;
            }
            for (int axis = 0; axis < 2; ++axis) {
              const auto width = core[axis + 2] - core[axis];
              anchors[i][axis] = core[axis] + width * center[axis] + span * (anchors[i][axis] - (core[axis] + .5 * width));
            }
          }
        }
      }
    }
    // Bounded hyperedge relaxation on colors/macros. One barycenter per crossing net, no pin clique, RC or STA.
    centers = anchors;
    for (int round = 0; round < 12; ++round) {
      auto next = anchors;
      std::vector<double> count(n, 1);
      for (const auto& e : edges) {
        Point sum = e.terminal.value_or(Point{});
        for (int i : e.nodes) {
          for (int k = 0; k < 2; ++k) {
            sum[k] += centers[i][k];
          }
        }
        for (int i : e.nodes) {
          ++count[i];
          for (int k = 0; k < 2; ++k) {
            next[i][k] += sum[k] / (e.nodes.size() + bool(e.terminal));
          }
        }
      }
      for (size_t i = 0; i < n; ++i) {
        if (!objects[i].fixed) {
          for (int k = 0; k < 2; ++k) {
            centers[i][k] = next[i][k] / count[i];
          }
        }
      }
    }
    std::vector<Point> chunk_centers, cut_centers;
    std::vector<Demand> chunk_demand;
    if (automatic) {
      p.global_footprints.resize(n);
      std::vector<Floorplan_color> groups;
      std::vector<int> extra;
      for (size_t i = 0; i < n; ++i) {
        const auto& o = objects[i];
        double space = demands[i].area;
        if (trial_density && !o.macro && p.density_source[i] == "design") {
          auto entry = learned_density.find(o.id);
          if (entry != learned_density.end() && entry->second > 0 && entry->second <= 1 && std::isfinite(o.area / entry->second)) {
            space = o.area / entry->second;
          }
        }
        const double side = std::sqrt(space);
        const auto size = o.macro ? macro_slot(o, p.pitch) : Point{side, side};
        for (int k : {0, 1}) {
          const double start = centers[i][k] - .5 * size[k];
          p.global_footprints[i][k] = start;
          p.global_footprints[i][k + 2] = start + size[k];
        }
        if (leader[i] != int(i)) {
          continue;
        }
        if (!supplies_color(i)) {
          extra.push_back(i);
          continue;
        }
        groups.push_back({color_members[i], costs[i], use_family ? std::string_view(family_scopes[i]) : std::string_view{}});
      }
      if (groups.empty()) {
        for (int i : extra) {
          groups.push_back({color_members[i], costs[i], {}});
        }
        extra.clear();
      }
      // Generated ties carry area and memory but cannot create another home.
      for (int i : extra) {
        auto& light = *std::ranges::min_element(groups, {}, &Floorplan_color::bytes);
        light.members.insert(light.members.end(), color_members[i].begin(), color_members[i].end());
        light.bytes = add_bytes(light.bytes, costs[i]);
      }
      spread_footprints(p.global_footprints, groups, core);
      auto pack = [&](const auto& members, const auto& tiles, auto* seeds) {
        // A user-supplied core cannot be recut. Check its actual track
        // phases in the worker when it admits only an exact fit.
        const auto room = tiles.size() == 1 && tiles.front() == core ? 0. : signal_pitch_dbu;
        return pack_slots(members, objects, p.pitch, tiles, seeds, room);
      };
      const double work = requested || (input && !input->select(chunk_plan_class, design).empty()) ? 0 : learn_work;
      tile_colors(p, core, groups, objects, flop_span_dbu, shared_nets(true), budget ? capacity : UINT64_MAX, std::max(1, requested), pack, work,
                  contact_tracks_per_dbu > 0 ? contact_tracks_per_dbu : std::min(tracks_per_dbu[0], tracks_per_dbu[1]), contact_grid);
      for (size_t j = 0; j < p.chunks.size(); ++j) {
        auto& c = p.chunks[j];
        c.id = c.partition = qualified("", std::to_string(j));
      }
    } else {
      // The home partition must not change when replay supplies refined physical macro or IO poses.
      // Order root colors by connectivity alone; use the anchored coordinates only for the spatial cut.
      std::vector<double> logical_order(n), logical_seed(n), degree(n, 1);
      for (size_t i = 0; i < n; ++i) {
        logical_order[i] = logical_seed[i] = unit(objects[i].id, 32452843);
      }
      for (const auto& edge : edges) {
        double center = 0;
        for (int i : edge.nodes) {
          center += logical_seed[i];
        }
        center /= edge.nodes.size();
        for (int i : edge.nodes) {
          logical_order[i] += center;
          ++degree[i];
        }
      }
      for (size_t i = 0; i < n; ++i) {
        logical_order[i] /= degree[i];
      }
      // Canonical local order makes the cut reusable independently of instance placement and external nets.
      // Only reuse a partition when the local object identities and resource counts match.
      using Shape = std::vector<std::tuple<bool, std::string, uint64_t>>;
      std::map<std::pair<std::string, Shape>, std::vector<size_t>> partitions;
      // Size every copy with the largest instance interface of that module, so an extra external
      // fanout on one core cannot silently produce a different partition for its siblings.
      std::map<std::tuple<std::string, bool, std::string>, uint64_t> max_cost;
      for (size_t i = 0; i < n; ++i) {
        const auto& o = objects[i];
        if (!o.module.empty() && leader[i] == int(i)) {
          auto& cost = max_cost[{o.module, o.macro, o.local}];
          cost = std::max(cost, costs[i]);
        }
      }
      for (auto& [scope, ids] : scopes) {
        // A sibling that fits retains its original internal order regardless of
        // how many of the other siblings need smaller worker homes.
        const bool split_scope = use_family && memory_split && std::accumulate(ids.begin(), ids.end(), uint64_t{}, [&](uint64_t sum, int i) {
                                                                 return add_bytes(sum, costs[i]);
                                                               }) > capacity;
        const bool pack = use_family ? split_scope : pack_hierarchy;
        std::sort(ids.begin(), ids.end(), [&](int i, int j) {
          if (pack) {
            return std::tie(objects[i].instance, objects[i].id, objects[i].macro) < std::tie(objects[j].instance, objects[j].id, objects[j].macro);
          }
          return std::tie(objects[i].local, objects[i].macro, objects[i].id) < std::tie(objects[j].local, objects[j].macro, objects[j].id);
        });
        if (!pack && scope.empty() && budget && std::none_of(ids.begin(), ids.end(), [&](int i) { return objects[i].macro; })) {
          // For unstructured logic, put objects near one another in the quotient placement in the same chunk.
          std::stable_sort(ids.begin(), ids.end(),
                           [&](int i, int j) { return std::tie(logical_order[i], objects[i].id) < std::tie(logical_order[j], objects[j].id); });
        }
        if (pack && connectivity) {
          order_connected(ids, budget ? capacity : std::numeric_limits<uint64_t>::max(), edges, leader, costs);
        }
        Shape shape;
        for (int i : ids) {
          const auto& o = objects[i];
          shape.emplace_back(
              o.macro, o.local,
              use_family || (packed && !packed->scope[i].empty()) || scope.empty() || o.module.empty() ? costs[i] : max_cost.at({o.module, o.macro, o.local}));
        }
        const auto module = use_family || (packed && !packed->scope[ids[0]].empty()) || scope.empty() ? std::string{} : objects[ids[0]].module;
        auto [it, added] = partitions.try_emplace({module, std::move(shape)});
        if (added && requested && pack_hierarchy) {
          // Keep contiguous hierarchy together. Near the desired load, prefer ending at a shallower instance boundary.
          std::vector<uint64_t> prefix(ids.size() + 1);
          std::vector<double> area_prefix(ids.size() + 1);
          std::vector<size_t> color_prefix(ids.size() + 1);
          for (size_t j = 0; j < ids.size(); ++j) {
            prefix[j + 1] = add_bytes(prefix[j], costs[ids[j]]);
            color_prefix[j + 1] = color_prefix[j] + supplies_color(ids[j]);
            area_prefix[j + 1] = area_prefix[j];
            for (int i : color_members[ids[j]]) {
              area_prefix[j + 1] += demands[i].area;
            }
          }
          const uint64_t limit = budget ? capacity : std::numeric_limits<uint64_t>::max();
          for (size_t begin = 0; begin < ids.size();) {
            const size_t bins = std::min(ids.size() - begin, std::max<size_t>(1, wanted > int(it->second.size()) ? wanted - it->second.size() : 1));
            double goal = std::min<double>(limit, double(prefix.back() - prefix[begin]) / bins);
            const double area_goal = (area_prefix.back() - area_prefix[begin]) / bins;
            double best = INFINITY;
            size_t cut = begin + 1;
            for (size_t end = begin + 1; end <= ids.size() - (bins - 1); ++end) {
              const double cost = prefix[end] - prefix[begin];
              if (cost > limit && end > begin + 1) {
                break;
              }
              if (color_prefix.back() - color_prefix[begin] >= bins
                  && (color_prefix[end] == color_prefix[begin] || color_prefix.back() - color_prefix[end] < bins - 1)) {
                continue;
              }
              unsigned depth = 0;
              if (end < ids.size()) {
                const auto& l = objects[ids[end - 1]].id;
                const auto& r = objects[ids[end]].id;
                for (size_t pos = 0; pos < std::min(l.size(), r.size()) && l[pos] == r[pos]; ++pos) {
                  depth += l[pos] == '.';
                }
              }
              double load = cost / std::max(1., goal);
              if (area_goal > 0) {
                load = std::lerp(load, (area_prefix[end] - area_prefix[begin]) / area_goal, area_weight);
              }
              double loss = std::abs(load - 1.) + .12 * depth;
              if (bins == 1 && end == ids.size()) {
                loss = -1;
              }
              if (loss < best) {
                best = loss;
                cut = end;
              }
              if (load > 1.5) {
                break;
              }
            }
            it->second.push_back(cut);
            begin = cut;
          }
        } else if (added) {
          uint64_t load = 0;
          for (size_t j = 0; j < ids.size(); ++j) {
            uint64_t cost = std::get<2>(it->first.second[j]);
            if (!single && budget && load && (load >= capacity || cost > capacity - load)) {
              it->second.push_back(j);
              load = 0;
            }
            load = add_bytes(load, cost);
          }
          it->second.push_back(ids.size());
        }
        size_t start = 0;
        for (auto end : it->second) {
          Fp_chunk c;
          c.bytes = predictor.baseline;
          for (size_t j = start; j < end; ++j) {
            const auto& group = color_members[ids[j]];
            c.objects.insert(c.objects.end(), group.begin(), group.end());
          }
          std::string slot = std::to_string(start);
          c.id = qualified(scope, slot);
          c.partition = module.empty() ? c.id : qualified(module, slot);
          p.chunks.push_back(std::move(c));
          start = end;
        }
      }
      // Build the memory-constrained hierarchy first. A requested count
      // changes its parallelism, without replacing the hierarchy by a flat order.
      if (use_family && wanted > 1 && p.chunks.size() > size_t(wanted) && obstacles.empty()) {
        for (auto& c : p.chunks) {
          c.bytes = 0;
          for (int i : c.objects) {
            c.bytes = add_bytes(c.bytes, estimate(objects[i]));
          }
        }
        join_scopes(p.chunks, objects, edges, wanted, budget ? capacity : UINT64_MAX);
      }
      if (p.core_cut || (use_family && p.chunks.size() < size_t(wanted) && obstacles.empty())) {
        const auto cut = [&](const std::vector<int>& ids, int count) {
          std::vector<int> compact(n, -1);
          std::vector<Cut_object> parts;
          std::vector<std::vector<int>> expand;
          double area = 0;
          uint64_t bytes = 0;
          const bool require_logic = std::ranges::count_if(ids, [&](int i) { return logic_color(objects[i]); }) >= count;
          auto vertices = leader;
          if (connectivity && require_logic && obstacles.empty()) {
            group_memory_slices(vertices, ids, objects, edges, color_members, costs, count, budget ? capacity : UINT64_MAX, p.pitch);
          }
          for (int i : ids) {
            const int root = vertices[i];
            if (compact[root] < 0) {
              compact[root] = parts.size();
              parts.emplace_back().color = require_logic ? logic_color(objects[root]) : supplies_color(root);
              expand.emplace_back();
            }
            compact[i] = compact[root];
            expand[compact[i]].push_back(i);
            auto& part = parts[compact[i]];
            part.macro |= objects[i].macro;
            const auto cost = estimate(objects[i]);
            part.bytes = add_bytes(part.bytes, cost);
            const auto& o = objects[i];
            const double space = o.macro ? footprint(o, p.pitch) : demands[i].area;
            part.area += space;
            for (int k : {0, 1}) {
              part.position[k] = std::lerp(part.position[k], centers[i][k], space / part.area);
            }
            area += space;
            bytes = add_bytes(bytes, cost);
          }
          for (auto& o : parts) {
            o.load = bytes ? std::lerp(double(o.bytes) / double(bytes), o.area / area, area_weight) : o.area / area;
          }
          std::vector<Cut_net> cut_nets;
          for (const auto& e : edges) {
            Cut_net net;
            const auto fix = [&](const Chunk_box& b) {
              if (!net.fixed) {
                net.fixed = b;
              }
              for (int k = 0; k < 2; ++k) {
                (*net.fixed)[k] = std::min((*net.fixed)[k], b[k]);
                (*net.fixed)[k + 2] = std::max((*net.fixed)[k + 2], b[k + 2]);
              }
            };
            for (int i : e.nodes) {
              if (compact[i] < 0) {
                fix({centers[i][0], centers[i][1], centers[i][0], centers[i][1]});
              } else {
                net.objects.push_back(compact[i]);
              }
            }
            if (e.terminal) {
              fix(e.terminal_bounds.value_or(Chunk_box{(*e.terminal)[0], (*e.terminal)[1], (*e.terminal)[0], (*e.terminal)[1]}));
            }
            if (parts.size() < ids.size()) {
              std::ranges::sort(net.objects);
              net.objects.erase(std::unique(net.objects.begin(), net.objects.end()), net.objects.end());
            }
            if (net.objects.size() > 1 || (net.fixed && !net.objects.empty())) {
              cut_nets.push_back(std::move(net));
            }
          }
          auto result = cut_core(core, free, count, budget ? capacity : 0, std::move(parts), cut_nets);
          for (auto& home : result) {
            auto groups = std::move(home.objects);
            home.objects.clear();
            for (int g : groups) {
              home.objects.insert(home.objects.end(), expand[g].begin(), expand[g].end());
            }
          }
          return result;
        };
        if (p.core_cut) {
          size_t slot = 0;
          const auto add = [&](std::vector<int> members) {
            std::sort(members.begin(), members.end(), [&](int i, int j) {
              return std::tie(objects[i].instance, objects[i].id, objects[i].macro) < std::tie(objects[j].instance, objects[j].id, objects[j].macro);
            });
            auto& c = p.chunks.emplace_back();
            c.id = c.partition = qualified("", std::to_string(slot));
            slot += members.size();
            c.objects = std::move(members);
          };
          if (saved_homes) {
            std::ranges::for_each(*saved_homes, add);
          } else {
            std::vector<int> ids;
            for (size_t i = 0; i < n; ++i) {
              if (!is_obstacle(i)) {
                ids.push_back(i);
              }
            }
            for (auto& home : cut(ids, cut_homes)) {
              add(std::move(home.objects));
              cut_centers.push_back({(home.box[0] + home.box[2]) / 2, (home.box[1] + home.box[3]) / 2});
            }
          }
        } else {
          // Lower the effective worker size, splitting the heaviest remaining
          // scope first. Leave the real budget and every unaffected home alone.
          const auto parents = std::move(p.chunks);
          p.chunks.clear();
          std::vector<int> pieces(parents.size(), 1), available(parents.size());
          std::vector<uint64_t> load(parents.size());
          for (size_t j = 0; j < parents.size(); ++j) {
            for (int i : parents[j].objects) {
              load[j] = add_bytes(load[j], estimate(objects[i]));
              available[j] += supplies_color(i);
            }
          }
          for (int count = parents.size(); count < wanted; ++count) {
            size_t best = parents.size();
            for (size_t j = 0; j < parents.size(); ++j) {
              if (pieces[j] < available[j] && (best == parents.size() || load[j] / pieces[j] > load[best] / pieces[best])) {
                best = j;
              }
            }
            if (best == parents.size()) {
              break;
            }
            ++pieces[best];
          }
          for (size_t j = 0; j < parents.size(); ++j) {
            const auto& parent = parents[j];
            if (pieces[j] == 1) {
              p.chunks.push_back(parent);
              continue;
            }
            size_t slot = 0;
            for (auto& home : cut(parent.objects, pieces[j])) {
              auto& c = p.chunks.emplace_back();
              c.id = c.partition = qualified(parent.id, std::to_string(slot++));
              c.objects = std::move(home.objects);
            }
          }
        }
      }
    }
    Home_history history;
    if (!scaffold && !home_edits.empty()) {
      // A fixed-macro island can use different IDs from the regular tiling.
      // Probe the matching scaffold before diagnosing an absent selector.
      bool source_exists = std::any_of(p.chunks.begin(), p.chunks.end(), [&](const auto& c) { return c.id == home_edits.front().first; });
      if (!source_exists
          && (exact_only || (!macro_islands && std::any_of(objects.begin(), objects.end(), [](const auto& o) { return o.fixed.has_value(); })))) {
        return {};
      }
      history = repartition(p.chunks, home_edits, objects, core, {site, row});
    }
    bool changed_density = false;
    for (size_t j = 0; j < p.chunks.size(); ++j) {
      auto& c = p.chunks[j];
      c.bytes = predictor.baseline;
      c.density = hints.get("chunk", c.id, hints.get("partition", c.partition, density));
      c.target_source = hints.values.contains({"chunk", c.id}) ? "chunk" : hints.values.contains({"partition", c.partition}) ? "partition" : "design";
      Point xy{};
      Demand d;
      Point largest{};
      double logic = 0, total = 0, learned_logic = 0, learned_space = 0, inherited_space = 0;
      for (int i : c.objects) {
        p.home[i] = j;
        const auto& o = objects[i];
        if (!o.macro && p.density_source[i] == "design") {
          p.density[i] = c.density;
          p.density_source[i] = c.target_source;
          // Allocate whitespace after the partition is known. This keeps
          // the cut stable and lets all four authored selector kinds win.
          if (trial_density && c.target_source == "design") {
            const auto it = learned_density.find(o.id);
            if (it != learned_density.end() && it->second != c.density && it->second > 0 && it->second <= 1 && std::isfinite(o.area / it->second)) {
              p.density[i] = it->second;
              p.density_source[i] = "learned";
              learned_logic += o.area;
              learned_space += o.area / it->second;
            }
          }
          demands[i].area = o.area / p.density[i];
        }
        inherited_space += p.density_source[i] == "learned" ? o.area / c.density : demands[i].area;
        c.bytes = add_bytes(c.bytes, estimate(o));
        include(d, demands[i]);
        // The solver expands a movable macro by its halo before legalization.
        // Keep seed rectangles physical, but reserve the complete envelope in the home.
        if (o.macro) {
          const auto slot = macro_slot(o, p.pitch);
          for (int k : {0, 1}) {
            largest[k] = std::max(largest[k], slot[k]);
          }
          if (d.bank_count == 0) {
            d.bank_pitch = slot;
          } else if (d.bank_pitch != slot) {
            d.bank_pitch = {};
          }
          ++d.bank_count;
          d.occupied += footprint(o, p.pitch) - o.area;
        }
        if (!o.macro) {
          logic += o.area;
        }
        total += o.area;
        for (int k = 0; k < 2; ++k) {
          xy[k] += centers[i][k] * o.area;
        }
      }
      if (learned_logic > 0) {
        c.target_source = "learned";
        if (std::abs(learned_space - learned_logic / c.density) <= 1e-10 * learned_space) {
          // A transfer inside the home uses exactly its former area. A
          // rounding difference must not tip a tie between lattice cuts.
          d.area = inherited_space;
        } else {
          // Fold only the learned shares into the inherited floor so
          // denser colors can free space for another home.
          c.density = std::min(1., logic / (learned_space + (logic - learned_logic) / c.density));
          changed_density = true;
        }
      }
      // Honor each color's actual density. A high-density color may
      // release space even if the surrounding home has a lower default.
      d.area += d.occupied;
      c.reserved = d.occupied = d.area;
      // Both dimensions have to work in physical units. The short side of
      // an adaptive home accommodates the widest padded pair or a padded
      // macro and eight flop equivalents, whichever needs more room.
      if (flop_span_dbu > 0 && p.chunks.size() > 1) {
        d.max_aspect = Chunk_shape::adaptive_max_aspect;
        for (int k : {0, 1}) {
          largest[k] = std::max(2 * largest[k], largest[k] + 8 * flop_span_dbu);
        }
      }
      for (int k : {0, 1}) {
        d.minimum[k] = std::max(d.minimum[k], largest[k]);
      }
      c.shape = {d.max_aspect, d.minimum};
      d.occupied = std::max(d.occupied, d.minimum[0] * d.minimum[1]);
      c.allowance = budget ? std::max(budget, c.bytes) : 0;
      chunk_centers.push_back({xy[0] / total, xy[1] / total});
      chunk_demand.push_back(d);

      if (!scaffold && !home_edits.empty() && budget && c.objects.size() > 1 && c.bytes > budget) {
        throw std::invalid_argument("chunk topology: " + c.id + " predicts " + std::to_string(c.bytes) + " bytes, above budget " + std::to_string(budget));
      }
    }
    for (size_t i = 0; i < n; ++i) {
      if (p.home[leader[i]] != p.home[i]) {
        if (saved_homes) {
          return {};
        }
        throw std::invalid_argument("chunk topology splits synthesis color " + objects[i].color_id);
      }
    }
    if (cut_centers.size() == p.chunks.size() && home_edits.empty()) {
      chunk_centers = cut_centers;
    }
    // Preserve retired selectors in the authored metadata for undo. A name
    // that never existed is still diagnosed, even in a structural edit.
    std::map<std::string, std::string> active_homes;
    std::set<std::string> active_partitions, retired;
    if (!history.empty()) {
      for (const auto& c : p.chunks) {
        active_homes[c.id] = c.partition;
        active_partitions.insert(c.partition);
      }
      for (const auto& [family, ids] : history) {
        if (!active_partitions.contains(family) && hints.values.contains({"partition", family})) {
          hints.used.emplace("partition", family);
        }
        for (const auto& id : ids) {
          if (!active_homes.contains(id)) {
            retired.insert(id);
            if (hints.values.contains({"chunk", id})) {
              hints.used.emplace("chunk", id);
            }
          }
        }
      }
    }
    auto validate_targets = [&] {
      if (hints.values.size() != hints.used.size()) {
        for (const auto& [key, value] : hints.values) {
          if (!hints.used.contains(key)) {
            throw std::invalid_argument("unknown chunk guidance selector " + key.first + ": " + key.second);
          }
        }
      }
    };
    // Hash logical/resource inputs in canonical object order; fixed macro poses are separately replayed physical state.
    uint64_t key = 14695981039346656037ULL;
    auto mix = [&](uint64_t v) { key = (key ^ v) * 1099511628211ULL; };
    auto text = [&](const std::string& s) {
      mix(s.size());
      key = livehd::hash_util::fnv1a64(s, key);
    };
    for (double v : core) {
      mix(std::bit_cast<uint64_t>(v));
    }
    mix(std::bit_cast<uint64_t>(site));
    mix(std::bit_cast<uint64_t>(row));
    if (flop_span_dbu > 0) {
      mix(std::bit_cast<uint64_t>(flop_span_dbu));
      mix(std::bit_cast<uint64_t>(Chunk_shape::adaptive_max_aspect));
      mix(automatic);
      if (automatic) {
        text("color-tiling-v6");
        mix(contact_track_stride);
        mix(std::bit_cast<uint64_t>(contact_merge_fraction));
        mix(std::bit_cast<uint64_t>(contact_grid.share));
        for (const auto& lines : contact_grid.lines) {
          mix(lines.size());
          for (auto t : lines) {
            mix(std::bit_cast<uint64_t>(t.start));
            mix(std::bit_cast<uint64_t>(t.step));
            mix(t.count);
          }
        }
        mix(std::bit_cast<uint64_t>(contact_tracks_per_dbu));
        mix(std::bit_cast<uint64_t>(signal_pitch_dbu));
        mix(requested);
      }
    }
    mix(budget);
    if (input) {
      for (auto* rec : input->select(chunk_guidance_class, design)) {
        if (rec->HasMember("topology") && !home_edits.empty()) {
          text(metadata::canonical((*rec)["topology"]));
        }
        if (rec->HasMember("interface_copies") && !(*rec)["interface_copies"].Empty()) {
          text(metadata::canonical((*rec)["interface_copies"]));
        }
        if (rec->HasMember("geometry") && !all_edits.empty()) {
          text(metadata::canonical((*rec)["geometry"]));
        }
        if (rec->HasMember("implementations") && (*rec)["implementations"].IsArray() && !(*rec)["implementations"].Empty()) {
          text(metadata::canonical((*rec)["implementations"]));
        }
      }
    }
    if (!predictor.context.empty()) {
      text(predictor.context);
    }
    for (const auto& c : p.chunks) {
      text(c.id);
      text(c.partition);
      mix(std::bit_cast<uint64_t>(c.density));
      for (int i : c.objects) {
        const auto& o = objects[i];
        text(o.id);
        mix(o.macro);
        if (!o.color_id.empty()) {
          text(o.color_id);
        }
        mix(o.cells);
        mix(o.pins);
        mix(o.nets);
        if (o.worker_halo[0] || o.worker_halo[1]) {
          mix(std::bit_cast<uint64_t>(o.worker_halo[0]));
          mix(std::bit_cast<uint64_t>(o.worker_halo[1]));
        }
        for (double v : {o.area, o.width, o.height, p.density[i]}) {
          mix(std::bit_cast<uint64_t>(v));
        }
      }
    }
    if (p.core_cut || wanted != requested) {
      mix(requested);
    }
    if (p.core_cut) {
      for (int i : obstacles) {
        text(objects[i].id);
        mix(objects[i].pins);
        mix(objects[i].nets);
        for (double v : *objects[i].fixed) {
          mix(std::bit_cast<uint64_t>(v));
        }
      }
    }
    // Detect a rewire even when it leaves all the pin counts unchanged. The fingerprint is independent of solver node order.
    std::vector<uint64_t> object_keys(n);
    for (size_t i = 0; i < n; ++i) {
      auto prior = key;
      key = 14695981039346656037ULL;
      text(objects[i].id);
      mix(objects[i].macro);
      object_keys[i] = key;
      key = prior;
    }
    auto endpoint_key = [&](const Edge& e) {
      uint64_t sum = 0;
      for (int i : e.nodes) {
        sum += object_keys[i];
      }
      if (e.terminal) {
        // A moved IO can change the chunk touching it, even if all cell counts
        // and endpoints are identical. Keep the edge set order-independent.
        const auto salt = key;
        key = 14695981039346656037ULL;
        text(e.name);
        if (e.terminal_bounds) {
          for (double xy : *e.terminal_bounds) {
            mix(std::bit_cast<uint64_t>(xy));
          }
        }
        mix(std::bit_cast<uint64_t>((*e.terminal)[0]));
        mix(std::bit_cast<uint64_t>((*e.terminal)[1]));
        sum ^= key;
        key = salt;
      }
      return std::rotl(sum ^ (sum >> 27), int(e.nodes.size() % 64));
    };
    uint64_t net_hash = 0;
    for (const auto& e : edges) {
      net_hash += endpoint_key(e);
    }
    mix(net_hash);
    mix(edges.size());
    p.input_key = key;
    // A fixed macro joins the home that holds its center. A wall may cross it: it does not move, and the cells of both
    // homes go around it.
    const auto adopt_obstacles = [&] {
      if (!p.core_cut) {
        return;
      }
      for (int i : obstacles) {
        const auto& b = *objects[i].fixed;
        const Point at{(b[0] + b[2]) / 2, (b[1] + b[3]) / 2};
        double best = std::numeric_limits<double>::infinity();
        for (size_t j = 0; j < p.chunks.size(); ++j) {
          const auto& home = p.chunks[j].box;
          const double distance = std::abs(at[0] - std::clamp(at[0], home[0], home[2])) + std::abs(at[1] - std::clamp(at[1], home[1], home[3]));
          if (distance < best) {
            best = distance;
            p.home[i] = j;
          }
        }
        auto& c = p.chunks[p.home[i]];
        c.objects.push_back(i);
        c.bytes = add_bytes(c.bytes, estimate(objects[i]));
        c.allowance = budget ? std::max(budget, c.bytes) : 0;
      }
      for (auto& c : p.chunks) {
        c.reserved += (c.box[2] - c.box[0]) * (c.box[3] - c.box[1]) - free.inside(c.box);
        std::sort(c.objects.begin(), c.objects.end(), [&](int i, int j) {
          return std::tie(objects[i].instance, objects[i].id, objects[i].macro) < std::tie(objects[j].instance, objects[j].id, objects[j].macro);
        });
      }
    };
    // An explicit saved plan is the pre-refinement home partition. A companion placement.state may already
    // have moved macros across its boundaries. Retain that partition when the design and guidance still match.
    auto compatible_record = [&](const rapidjson::Value& r) {
      if (!r.HasMember("input_key") || !r["input_key"].IsUint64() || r["input_key"].GetUint64() != p.input_key) {
        return false;
      }
      if (!r.HasMember("chunks") || !r["chunks"].IsArray() || r["chunks"].Size() != p.chunks.size()) {
        throw std::invalid_argument("invalid saved fp_plan chunks");
      }
      auto read_box = [&](const rapidjson::Value& v, const Chunk_box& outer, const char* field = "box_dbu") {
        const auto& coords = field && v.IsObject() && v.HasMember(field) ? v[field] : v;
        if (!coords.IsArray() || coords.Size() != 4) {
          throw std::invalid_argument("invalid saved fp_plan box");
        }
        Chunk_box b;
        for (unsigned k = 0; k < 4; ++k) {
          const auto& x = coords[k];
          if (!x.IsNumber() || !std::isfinite(x.GetDouble())) {
            throw std::invalid_argument("invalid fp_plan coordinate");
          }
          b[k] = x.GetDouble();
        }
        for (int k = 0; k < 2; ++k) {
          if (b[k] < outer[k] || b[k + 2] > outer[k + 2] || b[k] >= b[k + 2]) {
            throw std::invalid_argument("saved fp_plan box outside parent");
          }
          const double pitch = k ? row : site;
          for (int side : {k, k + 2}) {
            if (std::abs(std::remainder(b[side] - core[k], pitch)) > 1e-6) {
              throw std::invalid_argument("saved fp_plan box is off the placement lattice");
            }
          }
        }
        return b;
      };
      // Sweep chunk edges: children may share an edge, but never overlap or leave a hole.
      using Event = std::tuple<double, int, double, double>;
      std::vector<Event> events;
      double covered = 0;
      for (unsigned j = 0; j < p.chunks.size(); ++j) {
        const auto b = read_box(r["chunks"][j], core);
        if (automatic && b != p.chunks[j].box) {
          throw std::invalid_argument("saved fp_plan disagrees with merged tile bounds");
        }
        p.chunks[j].box = b;
      }
      adopt_obstacles();
      for (unsigned j = 0; j < p.chunks.size(); ++j) {
        auto& c = p.chunks[j];
        const auto& in = r["chunks"][j];
        if (!in.HasMember("id") || !in["id"].IsString() || c.id != in["id"].GetString() || !in.HasMember("members") || !in["members"].IsArray()
            || in["members"].Size() != c.objects.size()) {
          throw std::invalid_argument("saved fp_plan assignment mismatch");
        }
        if (!edits.empty()) {
          c.reference_box = read_box(in, core, "reference_box_dbu");
        }
        auto account = [&](const Chunk_box& home) {
          events.emplace_back(home[0], 1, home[1], home[3]);
          events.emplace_back(home[2], 0, home[1], home[3]);
          covered += (home[2] - home[0]) * (home[3] - home[1]);
        };
        if (automatic && !c.region.empty()) {
          if (!in.HasMember("region_dbu") || !in["region_dbu"].IsArray() || in["region_dbu"].Size() != c.region.size()) {
            throw std::invalid_argument("missing saved fp_plan tile");
          }
          for (unsigned k = 0; k < c.region.size(); ++k) {
            if (read_box(in["region_dbu"][k], c.box, nullptr) != c.region[k]) {
              throw std::invalid_argument("saved fp_plan region differs from merged tiles");
            }
            account(c.region[k]);
          }
        } else {
          if (automatic && in.HasMember("region_dbu")) {
            throw std::invalid_argument("unexpected saved fp_plan tile");
          }
          account(c.reference_box.value_or(c.box));
        }
        for (unsigned k = 0; k < c.objects.size(); ++k) {
          const auto& m = in["members"][k];
          int i = c.objects[k];
          if (!m.IsObject() || !m.HasMember("id") || !m["id"].IsString() || objects[i].id != m["id"].GetString() || !m.HasMember("macro")
              || !m["macro"].IsBool() || m["macro"].GetBool() != objects[i].macro) {
            throw std::invalid_argument("saved fp_plan color or macro does not match its home");
          }
          if (p.core_cut && is_obstacle(i)) {
            p.seeds[i] = *objects[i].fixed;
            continue;
          }
          p.seeds[i] = read_box(m, c.box);
          if (objects[i].width > p.seeds[i][2] - p.seeds[i][0] || objects[i].height > p.seeds[i][3] - p.seeds[i][1]) {
            throw std::invalid_argument("saved fp_plan slot is smaller than its object");
          }
        }
      }
      std::sort(events.begin(), events.end());
      std::map<double, double> active;
      for (auto [x, add, y, h] : events) {
        if (!add) {
          active.erase(y);
          continue;
        }
        auto it = active.lower_bound(y);
        if ((it != active.end() && it->first < h) || (it != active.begin() && std::prev(it)->second > y)) {
          throw std::invalid_argument("overlapping saved fp_plan chunks");
        }
        active.emplace_hint(it, y, h);
      }
      if (std::abs(covered - (core[2] - core[0]) * (core[3] - core[1])) > std::max(1., covered) * 1e-12) {
        throw std::invalid_argument("saved fp_plan chunks leave uncovered area");
      }
      return true;
    };
    const rapidjson::Value* replayed = nullptr;
    if (input) {
      auto records = input->select(chunk_plan_class, design);
      if (records.size() > 1) {
        throw std::invalid_argument("multiple fp_plan records for the design");
      }
      if (!records.empty() && compatible_record(*records.front())) {
        replayed = records.front();
      }
    }
    if (exact_only && !replayed) {
      return {};
    }
    bool kept_frame = automatic;
    const auto around = p.core_cut ? free : Free_area{};
    if (!replayed && !automatic) {
      std::vector<int> ids(p.chunks.size());
      std::iota(ids.begin(), ids.end(), 0);
      std::vector<Chunk_box> boxes(ids.size());
      const bool have_boxes = home_edits.empty() && packed && std::all_of(p.chunks.begin(), p.chunks.end(), [&](const auto& c) {
                                auto it = packed->boxes.find(c.id);
                                return it != packed->boxes.end() && (ids.size() == 1 || c.shape.fits(it->second));
                              });
      // The scaffold already proved these cuts. Retile only if guidance requests new space.
      if (!scaffold && !home_edits.empty() && !home_edits.back().before.empty()) {
        const auto& op = home_edits.back();
        int j = -1, child = -1;
        for (size_t i = 0; i < p.chunks.size(); ++i) {
          const auto& c = p.chunks[i];
          if (c.id == op.first) {
            j = i;
          }
          if (c.id == op.second) {
            child = i;
          }
          auto b = op.before.at(c.id == op.second && op.kind == Home_edit::split ? op.first : c.id);
          boxes[i] = b;
          chunk_centers[i] = {(b[0] + b[2]) / 2, (b[1] + b[3]) / 2};
        }
        if (op.kind == Home_edit::transfer) {
          kept_frame = true;
        } else if (op.kind == Home_edit::split) {
          kept_frame = tile({j, child}, boxes[j], {site, row}, chunk_demand, chunk_centers, boxes, around);
        } else {
          auto a = boxes[j], b = op.before.at(op.second);
          Chunk_box u{std::min(a[0], b[0]), std::min(a[1], b[1]), std::max(a[2], b[2]), std::max(a[3], b[3])};
          auto area = [](const auto& r) { return (r[2] - r[0]) * (r[3] - r[1]); };
          kept_frame = std::abs(area(a) + area(b) - area(u)) <= 1e-12 * area(u);
          boxes[j] = u;
          chunk_centers[j] = {(u[0] + u[2]) / 2, (u[1] + u[3]) / 2};
        }
        if (kept_frame) {
          for (size_t i = 0; i < boxes.size(); ++i) {
            const auto& b = boxes[i];
            const auto& d = chunk_demand[i];
            if (around.inside(b) < d.occupied) {
              kept_frame = false;
            }
            for (int k = 0; k < 2; ++k) {
              if (b[k + 2] - b[k] < d.minimum[k] || (d.fixed && ((*d.fixed)[k] < b[k] || (*d.fixed)[k + 2] > b[k + 2]))) {
                kept_frame = false;
              }
            }
          }
        }
      }
      if (kept_frame
          || (!(have_boxes && hints.values.empty() && !changed_density) && tile(ids, core, {site, row}, chunk_demand, chunk_centers, boxes, around))) {
        // All boxes were set by tile.
      } else if (have_boxes) {
        for (size_t j = 0; j < boxes.size(); ++j) {
          boxes[j] = packed->boxes.at(p.chunks[j].id);
        }
      } else if (requested > 1 && obstacles.empty() && (use_family || p.core_cut)
                 && tile_shelves(ids, core, {site, row}, chunk_demand, p.chunks, objects, boxes)) {
        kept_frame = true;
      } else {
        return {};
      }
      if ((shape_rank || (requested && !use_family)) && !kept_frame && !have_boxes && ids.size() > 1 && home_edits.empty()) {
        auto wire_cost = [&](const std::vector<Chunk_box>& frame) {
          double cost = 0;
          for (const auto& e : edges) {
            if (e.nodes.empty()) {
              continue;
            }
            Chunk_box b = {INFINITY, INFINITY, -INFINITY, -INFINITY};
            auto add = [&](Point xy) {
              for (int k = 0; k < 2; ++k) {
                b[k] = std::min(b[k], xy[k]);
                b[k + 2] = std::max(b[k + 2], xy[k]);
              }
            };
            for (int obj : e.nodes) {
              const auto& f = p.core_cut && is_obstacle(obj) ? *objects[obj].fixed : frame[p.home[obj]];
              add({(f[0] + f[2]) / 2, (f[1] + f[3]) / 2});
            }
            if (e.terminal) {
              add(*e.terminal);
            }
            cost += b[2] - b[0] + b[3] - b[1];
          }
          return cost;
        };
        // The density target that the fullest home needs, over the one of the plan.
        const auto fullest = [&](const std::vector<Chunk_box>& frame) {
          double most = 0;
          for (size_t j = 0; j < frame.size(); ++j) {
            most = std::max(most, chunk_demand[j].area / around.inside(frame[j]));
          }
          return most;
        };
        const double limit = 1. + 1e-12;
        p.shape_candidates.emplace_back(wire_cost(boxes), boxes);
        // Screen mirrored home assignments and alternative area splits on the same physical lattice. A smaller home has
        // shorter wires on paper; it must still keep the density target.
        for (int mask = 0; mask < 4; ++mask) {
          for (double bias : {.9, 1., 1.1}) {
            auto centers_try = chunk_centers;
            auto demand_try = chunk_demand;
            for (size_t j = 0; j < ids.size(); ++j) {
              for (int k = 0; k < 2; ++k) {
                if (mask & (1 << k)) {
                  centers_try[j][k] = -centers_try[j][k];
                }
              }
              demand_try[j].area *= j % 2 ? bias : 1 / bias;
              // Screen the actual biased proposal against the original
              // reservations below. Clamping it to a density boundary
              // would turn an infeasible trial into a different cut.
              demand_try[j].occupied = std::min(demand_try[j].occupied, demand_try[j].area);
            }
            auto trial = boxes;
            if (tile(ids, core, {site, row}, demand_try, centers_try, trial, around) && fullest(trial) <= limit) {
              double cost = wire_cost(trial);
              p.shape_candidates.emplace_back(cost, std::move(trial));
            }
          }
        }
        std::sort(p.shape_candidates.begin(), p.shape_candidates.end());
        auto distinct = std::unique(p.shape_candidates.begin(), p.shape_candidates.end());
        p.shape_candidates.erase(distinct, p.shape_candidates.end());
        if (shape_rank >= p.shape_candidates.size()) {
          throw std::invalid_argument("requested chunk shape rank exceeds distinct feasible frames");
        }
        boxes = p.shape_candidates[shape_rank].second;
      }
      if (ids.size() > 1 && !kept_frame && obstacles.empty() && home_edits.empty() && !shape_rank && !banks_fit(p.chunks, objects, boxes, {site, row})) {
        if (!tile_shelves(ids, core, {site, row}, chunk_demand, p.chunks, objects, boxes)) {
          return {};
        }
        kept_frame = true;
        p.shape_candidates.clear();
      }
      for (size_t j = 0; j < boxes.size(); ++j) {
        p.chunks[j].box = boxes[j];
      }
      adopt_obstacles();
    }
    if (scaffold) {
      return p;
    }
    if (automatic) {
      std::map<std::string, std::vector<Chunk_box>> masks;
      for (auto& c : p.chunks) {
        if (c.region.empty()) {
          continue;
        }
        masks.emplace(c.id, std::exchange(c.region, {}));
      }
      // Install real edges and worker exclusions before assigning any contacts.
      apply_chunk_regions(p, masks, objects, core, p.pitch);
    }
    struct Piece {
      std::vector<int> nodes;
      std::optional<Point> port;
    };
    std::vector<std::vector<Piece>> pieces(p.chunks.size());
    std::vector<Interface_net> wires;
    std::vector<uint64_t> endpoint_keys;
    // Track which local seed gets the final, standardized boundary contact.
    std::vector<std::vector<size_t>> piece_ids;
    for (const auto& edge : edges) {
      std::map<int, std::vector<int>> homes;
      for (int i : edge.nodes) {
        homes[p.home[i]].push_back(i);
      }
      if (homes.size() == 1 && !edge.terminal) {
        if (!replayed) {
          pieces[homes.begin()->first].push_back({std::move(homes.begin()->second), {}});
        }
        continue;
      }
      Interface_net wire{edge.name, edge.net_index, edge.terminal, {}, edge.terminal_bounds};
      std::vector<size_t> indices;
      for (auto& [j, ids] : homes) {
        std::string role;
        const auto& scope = objects[ids.front()].instance;
        if (!scope.empty() && !edge.terminal) {
          // Prefer the real driver name when local to this instance. Color-only summaries
          // have no pin names: match their local/remote endpoints, never a global net ordinal.
          if (edge.name.starts_with(scope + ".")) {
            role = "pin:" + edge.name.substr(scope.size() + 1);
          } else if (edge.nodes.size() <= 32) {
            std::vector<std::string> ends;
            for (int i : edge.nodes) {
              const auto& o = objects[i];
              ends.push_back(std::string(p.home[i] == j        ? "in:"
                                         : o.instance == scope ? "local:"
                                                               : "remote:")
                             + qualified(o.module, o.local) + (o.macro ? ":macro" : ":logic"));
            }
            std::sort(ends.begin(), ends.end());
            for (const auto& e : ends) {
              role += qualified(e, "");
            }
          }
        }
        wire.contacts.push_back({j, std::move(role), {}});
        if (automatic) {
          // Average distinct incident color and macro locations on each side.
          // A wide bus or a large fanout inside one color gets one vote.
          Point center{};
          for (int i : ids) {
            const auto& b = p.seeds[i];
            for (int k : {0, 1}) {
              center[k] += .5 * (b[k] + b[k + 2]) / ids.size();
            }
          }
          wire.contacts.back().origin = center;
        }
        if (!replayed) {
          indices.push_back(pieces[j].size());
          pieces[j].push_back({std::move(ids), {}});
        }
      }
      wires.push_back(std::move(wire));
      endpoint_keys.push_back(endpoint_key(edge));
      piece_ids.push_back(std::move(indices));
    }
    auto rules = read_template_rules(input, design);
    auto valid_edits = edits;
    if (!history.empty()) {
      std::erase_if(rules, [&](const auto& entry) { return history.contains(entry.first) && !active_partitions.contains(entry.first); });
      for (auto& [family, rule] : rules) {
        std::set<std::string> bound;
        std::erase_if(rule.instances, [&](const auto& kv) {
          return history.contains(family) && history.at(family).contains(kv.first) && (!active_homes.contains(kv.first) || active_homes.at(kv.first) != family);
        });
        for (const auto& [id, name] : rule.instances) {
          bound.insert(name);
        }
        std::erase_if(rule.forms, [&](const auto& kv) { return !bound.contains(kv.first); });
      }
      for (auto& e : valid_edits) {
        std::erase_if(e.locks, [&](const auto& id) { return retired.contains(id); });
      }
      std::erase_if(valid_edits, [&](const auto& e) {
        return retired.contains(e.move) || retired.contains(e.all_but) || retired.contains(e.reshape)
               || (e.all_but.empty() && e.move.empty() && e.reshape.empty() && e.locks.empty());
      });
    }
    // Keep a reference frame even if all geometry rules are currently dormant.
    if (!edits.empty() && valid_edits.empty()) {
      valid_edits.emplace_back();
    }
    std::vector<Chunk_box> saved_geometry;
    if (replayed && !edits.empty()) {
      for (const auto& c : p.chunks) {
        saved_geometry.push_back(c.box);
      }
    }
    refine_templates(p, wires, objects, rules, core, {site, row}, !replayed && !macro_islands && !p.core_cut && !kept_frame, valid_edits, copies, contact_keys,
                     signal_pitch_dbu);
    for (size_t i = 0; i < saved_geometry.size(); ++i) {
      if (p.chunks[i].box != saved_geometry[i]) {
        throw std::invalid_argument("saved chunk box disagrees with its geometry edits");
      }
    }
    for (size_t n_wire = 0; n_wire < wires.size(); ++n_wire) {
      const auto& w = wires[n_wire];
      for (size_t i = 0; i < w.contacts.size(); ++i) {
        const auto& tap = w.contacts[i];
        p.chunks[tap.home].ports.push_back({w.name, tap.xy, w.index, tap.role, tap.copy_source_net, endpoint_keys[n_wire]});
        if (!replayed) {
          pieces[tap.home][piece_ids[n_wire][i]].port = tap.xy;
        }
      }
    }
    if (!replayed && !automatic) {
      std::vector<Point> local(n);
      for (size_t j = 0; j < p.chunks.size(); ++j) {
        auto& c = p.chunks[j];
        const auto& b = c.box;
        for (int i : c.objects) {
          for (int k = 0; k < 2; ++k) {
            local[i][k] = objects[i].fixed ? centers[i][k] : b[k] + (b[k + 2] - b[k]) * unit(objects[i].local, k ? 15485863 : 32452843);
          }
        }
      }
      // Timing-free macro planning inside each rectangle: optimize only the color/macro nodes
      // against local nets and the chunk's boundary contacts, then give the cell placer a spatial seed.
      auto base = local;
      std::vector<double> count(n);
      for (int round = 0; round < 8; ++round) {
        auto next = base;
        std::fill(count.begin(), count.end(), 1.);
        for (const auto& group : pieces) {
          for (const auto& piece : group) {
            Point sum = piece.port.value_or(Point{});
            for (int i : piece.nodes) {
              for (int k = 0; k < 2; ++k) {
                sum[k] += local[i][k];
              }
            }
            for (int i : piece.nodes) {
              ++count[i];
              for (int k = 0; k < 2; ++k) {
                next[i][k] += sum[k] / (piece.nodes.size() + bool(piece.port));
              }
            }
          }
        }
        for (size_t i = 0; i < n; ++i) {
          if (objects[i].fixed) {
            next[i] = local[i];
          } else {
            for (int k = 0; k < 2; ++k) {
              next[i][k] /= count[i];
            }
          }
        }
        relax_shared_colors(p, objects, local, next);
        local.swap(next);
      }
      for (const auto& c : p.chunks) {
        std::vector<int> members;
        for (int i : c.objects) {
          if (p.core_cut && is_obstacle(i)) {
            p.seeds[i] = *objects[i].fixed;
          } else {
            const auto& o = objects[i];
            if (o.macro && !o.fixed) {
              demands[i].minimum = macro_slot(o, p.pitch);
              demands[i].area = footprint(o, p.pitch);
            }
            members.push_back(i);
          }
        }
        if (!tile(members, c.box, {site, row}, demands, local, p.seeds, around, Tile_kind::seeds)) {
          if (!seed_dense_home(c, objects, {site, row}, p.seeds)) {
            return {};
          }
          // A macro shelf can leave disconnected whitespace. Keep the
          // ordinary whole-home start as the control. A density proposal
          // must still change the soft logic starts to test its allocation.
          if (c.target_source != "learned") {
            continue;
          }
          std::vector<int> logic;
          for (int i : c.objects) {
            if (!objects[i].macro && !objects[i].fixed) {
              logic.push_back(i);
            }
          }
          if (logic.size() > 1 && logic.size() < c.objects.size() && !tile(logic, c.box, {site, row}, demands, local, p.seeds, around, Tile_kind::seeds)) {
            // A failed recursive cut can have written a partial tree.
            for (int i : logic) {
              p.seeds[i] = c.box;
            }
          }
        }
      }
    }
    validate_targets();
    for (const auto& [pair, edit] : steps) {
      apply_chunk_step(p, *edit, objects, {site, row});
    }
    apply_chunk_regions(p, regions, objects, core, {site, row});
    // Recheck the actual frame, including saved geometry, edited seams
    // and each side's share of overlaps. A seed is never a waiver of space.
    for (auto& c : p.chunks) {
      const auto area = [](const Chunk_box& b) { return (b[2] - b[0]) * (b[3] - b[1]); };
      const double room = c.region.empty() ? area(c.box) - .5 * c.shared_dbu2
                                           : std::accumulate(c.region.begin(), c.region.end(), 0., [&](double a, const auto& b) { return a + area(b); });
      if (room + room * 1e-12 < c.reserved) {
        return {};
      }
      if (predictor.context.starts_with(route_memory_prefix)) {
        size_t cells = 0, incidences = 0;
        for (int i : c.objects) {
          cells += objects[i].cells;
          incidences += objects[i].pins + objects[i].nets;
        }
        const auto bytes = add_bytes(predictor.baseline, p.route_workspace(c.worker_box(), cells, incidences));
        if (budget && bytes > budget && bytes > c.bytes) {
          return {};
        }
        c.bytes = std::max(c.bytes, bytes);
      }
    }
    if (replayed && replay_learned_ports) {
      p.learned_ports_restored = restore_learned_ports(p, *replayed);
    } else if (!replayed && prior_chunk_plan && rules.empty() && copies.empty()) {
      p.retained_nets = retain_compatible_ports(p, objects, *prior_chunk_plan, design);
    }
    if (all_edits.size() != edits.size() || p.learned_ports_restored || p.retained_nets) {
      std::vector<size_t> tap_index(p.chunks.size());
      for (auto& w : wires) {
        for (auto& tap : w.contacts) {
          tap.xy = p.chunks[tap.home].ports[tap_index[tap.home]++].xy;
        }
      }
      measure_chunk_ports(p, wires, core);
    }
    return p;
  };
  if (automatic) {
    auto p = solve(requested, false, nullptr, false, only_saved);
    if (!p && !only_saved) {
      throw Chunk_plan_infeasible("fp_plan: insufficient usable area for the assigned densities and padded memories");
    }
    return p;
  }
  const bool adjustable = requested > 1 && !shape_rank && connectivity && home_edits.empty() && all_edits.empty() && copies.empty()
                          && (!input || input->select(chunk_guidance_class, design).empty());
  // Two kinds of saved plans tell their homes apart only by their members: the names of their homes or the wires of the
  // planned design decided them. Take the members from the record, the normal checks decide whether it still applies.
  if (input && !single) {
    const auto rec = input->select(chunk_plan_class, design);
    const auto flag = [&](const char* name) { return rec[0]->HasMember(name) && (*rec[0])[name].IsBool() && (*rec[0])[name].GetBool(); };
    // Recreate a reduced hierarchy at the count that fit. Its fingerprint also checks the original request.
    if (adjustable && !rec.empty() && !flag("macro_islands") && !flag("core_cut") && (*rec[0]).HasMember("chunks") && (*rec[0])["chunks"].IsArray()) {
      const auto count = (*rec[0])["chunks"].Size();
      if (count > 1 && count < unsigned(requested)) {
        if (auto p = solve(count, false, nullptr, false, true)) {
          return std::move(*p);
        }
      }
    }
    if (!rec.empty() && (flag("macro_islands") || flag("core_cut")) && rec[0]->HasMember("budget_bytes") && (*rec[0])["budget_bytes"].IsUint64()
        && (*rec[0])["budget_bytes"].GetUint64() == budget && rec[0]->HasMember("chunks") && (*rec[0])["chunks"].IsArray()) {
      Packed saved;
      saved.scope.resize(objects.size());
      Homes homes;
      size_t assigned = 0;
      std::map<std::pair<bool, std::string>, int> lookup;
      for (size_t i = 0; i < objects.size(); ++i) {
        lookup[{objects[i].macro, objects[i].id}] = i;
      }
      for (const auto& c : (*rec[0])["chunks"].GetArray()) {
        if (!c.IsObject() || !c.HasMember("members") || !c["members"].IsArray() || !c.HasMember("id") || !c["id"].IsString()) {
          continue;
        }
        std::vector<int> ids;
        for (const auto& m : c["members"].GetArray()) {
          if (!m.IsObject() || !m.HasMember("id") || !m["id"].IsString() || !m.HasMember("macro") || !m["macro"].IsBool()) {
            continue;
          }
          auto it = lookup.find({m["macro"].GetBool(), m["id"].GetString()});
          if (it != lookup.end()) {
            ids.push_back(it->second);
          }
        }
        if (!ids.empty()) {
          auto s = packed_scope(ids, objects);
          if (qualified(s, "0") == c["id"].GetString()) {
            for (auto i : ids) {
              saved.scope[i] = s;
            }
          }
        }
        std::erase_if(ids, is_obstacle);
        assigned += ids.size();
        homes.push_back(std::move(ids));
      }
      if (flag("macro_islands")) {
        if (auto p = solve(requested, true, &saved, false, true)) {
          return std::move(*p);
        }
      } else if (assigned + obstacles.size() == objects.size()) {
        if (auto p = solve(requested, false, nullptr, false, true, homes.size(), &homes)) {
          return std::move(*p);
        }
      }
    }
  }
  const bool cut_first = !single && !obstacles.empty() && obstacles.size() < objects.size();
  // With no repeated hierarchy, use the same load-bounded net cuts for
  // movable memories. They travel with their logic through each cut.
  if (!only_saved && split && !select_family && obstacles.empty() && macro_area > 0 && connectivity && (requested || auto_scopes || pack_scopes)
      && home_edits.empty()) {
    const auto need = memory_split ? 1 + (whole - predictor.baseline - 1) / capacity : 1;
    const int homes = std::max(requested, int(std::min<uint64_t>(need, colors)));
    if (auto cut = homes > 1 ? solve(requested, false, nullptr, false, false, homes) : std::nullopt;
        cut && cut->chunks.size() == size_t(homes)
        && (!budget || std::ranges::all_of(cut->chunks, [&](const auto& c) { return c.bytes <= budget || c.objects.size() == 1; }))) {
      return std::move(*cut);
    }
  }
  // A plan that was made while its macros could still move keeps its homes after the macros are fixed.
  if (auto p = solve(requested, false, nullptr, false, only_saved || (cut_first && !select_family))) {
    return std::move(*p);
  }
  if (only_saved) {
    return {};
  }
  if (cut_first) {
    uint64_t bytes = 0;
    for (size_t i = 0; i < objects.size(); ++i) {
      bytes = add_bytes(bytes, is_obstacle(i) ? 0 : estimate(objects[i]));
    }
    // Colors are indivisible and the macros join late, so the fewest homes that the memory allows can still leave one over
    // its target. Ask for more then, and settle for the first plan when that does not help.
    const int movable = objects.size() - obstacles.size();
    const int least = std::max(std::max(2, requested), budget && capacity ? int(std::min<uint64_t>(movable, bytes / capacity + 1)) : 0);
    std::optional<Chunk_plan> first;
    for (int homes = least; homes <= 2 * least; ++homes) {
      auto p = solve(requested, false, nullptr, false, false, homes);
      if (p && (!budget || std::ranges::all_of(p->chunks, [&](const auto& c) {
            return c.bytes <= budget || c.objects.size() - std::ranges::count_if(c.objects, is_obstacle) <= 1;
          }))) {
        return std::move(*p);
      }
      if (!first) {
        first = std::move(p);
      }
    }
    if (first) {
      return std::move(*first);
    }
  } else if (!single) {
    // One more cut can divide a narrow strip across its long axis. Fewer
    // homes can also remove a stranded sliver. Never relax a worker budget,
    // split a color or change the topology of an authored plan to get there.
    const auto fits_budget = [&](const Chunk_plan& p) { return !budget || std::ranges::all_of(p.chunks, [&](const auto& c) { return c.bytes <= budget; }); };
    if (adjustable) {
      for (int homes : {requested + 1, requested - 1}) {
        if (homes < 2 || homes > colors) {
          continue;
        }
        if (auto alt = solve(requested, false, nullptr, false, false, homes); alt && fits_budget(*alt)) {
          return std::move(*alt);
        }
      }
    }
    std::optional<Chunk_plan> one_home;
    if (auto fine = solve(requested, true, nullptr, true)) {
      auto packed = pack_islands(*fine, objects);
      if (auto p = solve(requested, true, &packed)) {
        if (!adjustable || p->chunks.size() > 1) {
          return std::move(*p);
        }
        if (fits_budget(*p)) {
          one_home = std::move(p);
        }
      }
    }
    if (adjustable) {
      // Snapping cuts and fitting whole colors makes feasibility nonmonotonic. Sample
      // smaller counts, then check the last interval from the top. This bounds the
      // extra work to O(sqrt(requested)) cuts before accepting a single home.
      const auto retry = [&](int count) -> std::optional<Chunk_plan> {
        if (auto p = solve(count, false); p && p->chunks.size() == size_t(count) && fits_budget(*p)) {
          return p;
        }
        if (count < requested - 1) {
          if (auto p = solve(requested, false, nullptr, false, false, count); p && fits_budget(*p)) {
            return p;
          }
        }
        return {};
      };
      const int stride = std::ceil(std::sqrt(requested));
      for (int high = requested; high > 2;) {
        const int low = std::max(2, high - stride);
        if (auto coarse = retry(low)) {
          for (int count = high - 1; count > low; --count) {
            if (auto finer = retry(count)) {
              return std::move(*finer);
            }
          }
          return std::move(*coarse);
        }
        high = low;
      }
      if (one_home) {
        return std::move(*one_home);
      }
    }
  }
  std::ostringstream reason;
  reason << "fp_plan: no rectangular cut can accommodate the assigned color densities and padded macros with a maximum chunk aspect of "
         << (flop_span_dbu > 0 ? Chunk_shape::adaptive_max_aspect : Chunk_shape{}.max_aspect) << ":1 inside " << core[0] << ',' << core[1] << ".." << core[2]
         << ',' << core[3] << " DBU";
  size_t shown = 0;
  for (const auto& o : objects) {
    if (shown++ == 32) {
      break;
    }
    reason << "; " << o.id << " (" << o.width << 'x' << o.height << ", " << o.cells << " cells";
    if (!o.instance.empty()) {
      reason << ", scope " << o.instance;
    }
    if (o.fixed) {
      reason << ", fixed " << (*o.fixed)[0] << ',' << (*o.fixed)[1] << ".." << (*o.fixed)[2] << ',' << (*o.fixed)[3];
    }
    reason << ')';
  }
  throw Chunk_plan_infeasible(reason.str());
}
rapidjson::Document Chunk_model::record(const Chunk_plan& p, const std::string& design) const {
  rapidjson::Document d(rapidjson::kObjectType);
  auto& a = d.GetAllocator();
  auto str = [&](const std::string& s) { return rapidjson::Value(s.data(), s.size(), a); };
  auto box = [&](const Chunk_box& b) {
    rapidjson::Value v(rapidjson::kArrayType);
    for (auto n : b) {
      v.PushBack(n, a);
    }
    return v;
  };
  d.AddMember("class", rapidjson::StringRef(chunk_plan_class), a)
      .AddMember("id", "fp_plan", a)
      .AddMember("design", str(design), a)
      .AddMember("schema_version", 1, a)
      .AddMember("budget_bytes", p.budget, a)
      .AddMember("input_key", p.input_key, a);
  if (!p.fine_tiles.empty()) {
    d.AddMember("congested_merges", uint64_t(p.congested_merges), a)
        .AddMember("contact_extensions", uint64_t(p.contact_extensions), a)
        .AddMember("congested_boundaries", uint64_t(p.congested_boundaries), a)
        .AddMember("initial_contact_pressure", p.initial_contact_pressure, a)
        .AddMember("final_contact_pressure", p.final_contact_pressure, a);
    if (!p.tile_trials.empty()) {
      rapidjson::Value trials(rapidjson::kArrayType);
      for (const auto& t : p.tile_trials) {
        rapidjson::Value stats(rapidjson::kObjectType);
        using Order = Chunk_plan::Merge_order;
        const auto* order = t.order == Order::matching ? "matching" : t.order == Order::crossings ? "crossings" : "compact";
        stats.AddMember("chunks", uint64_t(t.homes), a)
            .AddMember("peak_cells", uint64_t(t.peak_cells), a)
            .AddMember("merge_order", rapidjson::StringRef(order), a)
            .AddMember("weighted_pins", t.terminals, a)
            .AddMember("minimum_crossings", t.terminals / 2, a)
            .AddMember("estimated_crossings", t.estimated_crossings(), a)
            .AddMember("peak_pressure", t.peak_pressure, a)
            .AddMember("preferred_pressure", t.preferred_pressure(), a)
            .AddMember("score", t.score, a);
        trials.PushBack(stats, a);
      }
      d.AddMember("tile_trials", trials, a);
    }
    rapidjson::Value fine(rapidjson::kArrayType);
    for (const auto& t : p.fine_tiles) {
      rapidjson::Value entry(rapidjson::kObjectType), pieces(rapidjson::kArrayType), members(rapidjson::kArrayType);
      for (const auto& b : t.pieces) {
        pieces.PushBack(box(b), a);
      }
      for (int i : t.members) {
        members.PushBack(str(objects[i].id), a);
      }
      entry.AddMember("chunk", p.home[t.members.front()], a).AddMember("pieces_dbu", pieces, a).AddMember("members", members, a);
      fine.PushBack(entry, a);
    }
    d.AddMember("fine_tiles", fine, a).AddMember("fine_overlap_dbu2", p.fine_overlap, a).AddMember("global_overlap_dbu2", p.selected_overlap, a);
  }
  if (!p.predictor.context.empty()) {
    rapidjson::Value mem(rapidjson::kObjectType), feature(rapidjson::kArrayType), rate(rapidjson::kArrayType), maxima(rapidjson::kArrayType);
    for (unsigned j = 0; j < 4; ++j) {
      feature.PushBack(p.counts[j], a);
      rate.PushBack(p.predictor.rate[j], a);
      maxima.PushBack(p.predictor.observed_max[j], a);
    }
    const bool extrapolated = !p.predictor.covers(p.counts);
    mem.AddMember("context", str(p.predictor.context), a)
        .AddMember("samples", p.predictor.samples, a)
        .AddMember("baseline_bytes", p.predictor.baseline, a)
        .AddMember("counts", feature, a)
        .AddMember("bytes_per_unit", rate, a)
        .AddMember("observed_max_counts", maxima, a)
        .AddMember("extrapolating", extrapolated, a)
        .AddMember("whole_design_bytes", p.predictor.peak(p.counts), a)
        .AddMember("baseline_exhausts_budget", p.budget && p.predictor.baseline >= p.budget, a);
    d.AddMember("memory_prediction", mem, a);
  }
  if (!p.repeated_family.members.empty()) {
    rapidjson::Value family(rapidjson::kObjectType), siblings(rapidjson::kArrayType);
    for (const auto& member : p.repeated_family.members) {
      rapidjson::Value item(rapidjson::kObjectType);
      item.AddMember("scope", str(member.scope), a)
          .AddMember("cells", uint64_t(member.cells), a)
          .AddMember("macros", uint64_t(member.macros), a)
          .AddMember("template_colors", uint64_t(member.template_colors), a);
      siblings.PushBack(item, a);
    }
    family.AddMember("siblings", siblings, a)
        .AddMember("glue_cells", uint64_t(p.repeated_family.glue_cells), a)
        .AddMember("shared_color_uses_per_copy", uint64_t(p.repeated_family.shared_color_uses), a);
    d.AddMember("repeated_scope_candidate", family, a);
  }
  if (!p.shape_candidates.empty()) {
    rapidjson::Value alternatives(rapidjson::kArrayType);
    for (auto& [cost, frames] : p.shape_candidates) {
      rapidjson::Value row(rapidjson::kObjectType), rects(rapidjson::kArrayType);
      for (auto& frame : frames) {
        rects.PushBack(box(frame), a);
      }
      row.AddMember("center_hpwl_dbu", cost, a).AddMember("boxes_dbu", rects, a);
      alternatives.PushBack(row, a);
    }
    d.AddMember("shape_candidates", alternatives, a).AddMember("shape_rank", shape_rank, a);
  }
  rapidjson::Value communication(rapidjson::kObjectType);
  communication.AddMember("crossing_nets", uint64_t(p.crossing_nets), a)
      .AddMember("center_hpwl_dbu", p.center_hpwl, a)
      .AddMember("pin_hpwl_dbu", p.port_hpwl, a);
  if (p.retained_nets) {
    communication.AddMember("retained_nets", uint64_t(p.retained_nets), a);
  }
  communication.AddMember("pin_sweeps", p.pin_sweeps, a).AddMember("pins_converged", p.pins_converged, a);
  rapidjson::Value anchors(rapidjson::kArrayType);
  for (const auto& [id, b] : p.fixed_contacts) {
    rapidjson::Value t(rapidjson::kObjectType);
    t.AddMember("net_index", uint64_t(id), a).AddMember("box_dbu", box(b), a);
    anchors.PushBack(t, a);
  }
  communication.AddMember("fixed_contacts", anchors, a);
  d.AddMember("communication", communication, a);
  rapidjson::Value route(rapidjson::kObjectType), loads(rapidjson::kArrayType);
  for (const auto& cell : p.route.load) {
    rapidjson::Value v(rapidjson::kArrayType);
    v.PushBack(cell[0], a).PushBack(cell[1], a);
    loads.PushBack(v, a);
  }
  route.AddMember("bins", Chunk_route_grid::bins, a)
      .AddMember("frame_dbu", box(p.route.frame), a)
      .AddMember("peak_horizontal", p.route.peak_h, a)
      .AddMember("peak_vertical", p.route.peak_v, a)
      .AddMember("loads", loads, a);
  d.AddMember("route_demand", route, a);
  if (track_pitch > 0 && !p.home.empty()) {
    Chunk_demand map(p.route.frame, 128 * track_pitch, tracks_per_dbu);
    for (size_t i = 0; i < objects.size(); ++i) {
      const auto& b = p.seeds[i];
      if (objects[i].macro) {
        map.reserve(b, objects[i].route_blockage);
      } else {
        double utilization = objects[i].area / std::max(1., (b[2] - b[0]) * (b[3] - b[1]));
        double reserve = std::clamp(utilization, 0., .8);
        map.reserve(b, {reserve, reserve}, true);
      }
    }
    Chunk_demand boundary_map(p.route.frame, 128 * track_pitch, tracks_per_dbu);
    std::map<size_t, std::vector<Chunk_demand::Pair>> taps;
    for (const auto& c : p.chunks) {
      for (const auto& port : c.ports) {
        taps[port.net_index].push_back(port.xy);
      }
      for (int i : c.objects) {
        const auto& seed = p.seeds[i];
        if (objects[i].macro) {
          boundary_map.reserve(objects[i].macro_footprint(seed), objects[i].route_blockage);
          continue;
        }
        std::vector<Chunk_box> parts;
        double area = 0;
        const auto add = [&](const Chunk_box& r) {
          Chunk_box b{std::max(r[0], seed[0]), std::max(r[1], seed[1]), std::min(r[2], seed[2]), std::min(r[3], seed[3])};
          if (b[2] > b[0] && b[3] > b[1]) {
            parts.push_back(b);
            area += (b[2] - b[0]) * (b[3] - b[1]);
          }
        };
        if (c.region.empty()) {
          add(c.box);
        } else {
          for (const auto& r : c.region) {
            add(r);
          }
        }
        if (parts.empty()) {
          // A seed wholly inside a donated tab deposits demand in the nearest owned slab.
          const double x = (seed[0] + seed[2]) * .5, y = (seed[1] + seed[3]) * .5;
          const auto dist = [&](const Chunk_box& b) { return std::abs(x - std::clamp(x, b[0], b[2])) + std::abs(y - std::clamp(y, b[1], b[3])); };
          const auto r = c.region.empty()
                             ? c.box
                             : *std::min_element(c.region.begin(), c.region.end(), [&](const auto& lhs, const auto& rhs) { return dist(lhs) < dist(rhs); });
          parts.push_back(r);
          area = (r[2] - r[0]) * (r[3] - r[1]);
        }
        double reserve = std::clamp(objects[i].area / std::max(1., area), 0., .8);
        for (const auto& b : parts) {
          boundary_map.reserve(b, {reserve, reserve}, true);
        }
      }
    }
    for (const auto& edge : edges) {
      if (edge.nodes.empty()) {
        continue;
      }
      const int home = p.home[edge.nodes.front()];
      if (!edge.terminal && std::ranges::all_of(edge.nodes, [&](int i) { return p.home[i] == home; })) {
        continue;
      }
      std::vector<Chunk_demand::Pair> points;
      for (int i : edge.nodes) {
        const auto& b = p.seeds[i];
        points.push_back({(b[0] + b[2]) / 2, (b[1] + b[3]) / 2});
      }
      if (edge.terminal) {
        points.push_back(*edge.terminal);
      }
      map.route(points);
      if (auto it = taps.find(edge.net_index); it != taps.end()) {
        points.insert(points.end(), it->second.begin(), it->second.end());
      }
      boundary_map.route(std::move(points));
    }
    d.AddMember("boundary_routing", boundary_map.record(d, 128), a);
    auto grid = map.record(d, 128);
    rapidjson::Value rates(rapidjson::kArrayType);
    for (auto rate : tracks_per_dbu) {
      rates.PushBack(rate, a);
    }
    rapidjson::Value patterns(rapidjson::kArrayType);
    for (auto& t : routing_patterns) {
      rapidjson::Value pattern(rapidjson::kObjectType);
      pattern.AddMember("layer", str(t.layer), a)
          .AddMember("direction", t.axis, a)
          .AddMember("start", t.start, a)
          .AddMember("step", t.step, a)
          .AddMember("count", t.count, a);
      patterns.PushBack(pattern, a);
    }
    if (signal_pitch_dbu > 0) {
      rapidjson::Value policy(rapidjson::kObjectType);
      policy.AddMember("enabled", spread, a)
          .AddMember("wide_count", Io_spread_policy::wide_count, a)
          .AddMember("tracks", Io_spread_policy::tracks, a)
          .AddMember("corner_tracks", Io_spread_policy::corner_tracks, a)
          .AddMember("corner_cap_dbu", Io_spread_policy::max_corner_tracks * signal_pitch_dbu, a)
          .AddMember("share", Io_spread_policy::share, a)
          .AddMember("max_pitch_dbu", Io_spread_policy::max_pitch_tracks * signal_pitch_dbu, a);
      grid.AddMember("io_spacing", policy, a);
    }
    grid.AddMember("track_patterns", patterns, a);
    grid.AddMember("track_pitch_dbu", track_pitch, a).AddMember("tracks_per_dbu", rates, a);
    d.AddMember("coarse_routing", grid, a);
  }
  if (!p.chunks.empty() && p.chunks.front().reference_box) {
    rapidjson::Value overlaps(rapidjson::kArrayType), geom(rapidjson::kObjectType);
    double shared = 0;
    for (const auto& o : p.overlaps) {
      rapidjson::Value e(rapidjson::kObjectType);
      e.AddMember("a", str(p.chunks[o.a].id), a).AddMember("b", str(p.chunks[o.b].id), a).AddMember("box_dbu", box(o.box), a);
      overlaps.PushBack(e, a);
      shared += (o.box[2] - o.box[0]) * (o.box[3] - o.box[1]);
    }
    geom.AddMember("overlaps", overlaps, a)
        .AddMember("shared_dbu2", shared, a)
        .AddMember("independent_cycles", p.overlap_cycles, a)
        .AddMember("overlap_feedback_rounds", p.overlaps.empty() ? 0 : 8, a);
    d.AddMember("geometry", geom, a);
  }
  if (p.macro_islands) {
    d.AddMember("macro_islands", true, a);
  }
  if (p.core_cut) {
    d.AddMember("core_cut", true, a);
  }
  rapidjson::Value chunks(rapidjson::kArrayType);
  for (const auto& c : p.chunks) {
    rapidjson::Value v(rapidjson::kObjectType), members(rapidjson::kArrayType);
    double cells = 0, macros = 0, logic_reserved = 0;
    unsigned fixed_macros = 0;
    std::set<std::string> scopes;
    for (int i : c.objects) {
      const auto& o = objects[i];
      const double space = footprint(o, p.pitch);
      (o.macro ? macros : cells) += space;
      if (!o.macro) {
        logic_reserved += o.area / p.density[i];
      }
      fixed_macros += o.macro && o.fixed.has_value();
      if (!o.instance.empty()) {
        scopes.insert(o.instance);
      }
      rapidjson::Value m(rapidjson::kObjectType);
      m.AddMember("id", str(o.id), a)
          .AddMember("macro", o.macro, a)
          .AddMember("cells", uint64_t(o.cells), a)
          .AddMember("box_dbu", box(p.seeds[i]), a)
          .AddMember("area_dbu2", o.area, a)
          .AddMember("density", p.density[i], a)
          .AddMember("density_source", str(p.density_source[i]), a)
          .AddMember("reserved_dbu2", space / p.density[i], a);
      if (!p.global_footprints.empty()) {
        m.AddMember("global_footprint_dbu", box(p.global_footprints[i]), a);
      }
      if (o.macro) {
        m.AddMember("footprint_dbu", box(o.macro_footprint(p.seeds[i])), a);
        if (o.worker_halo[0] || o.worker_halo[1]) {
          rapidjson::Value halo(rapidjson::kArrayType);
          halo.PushBack(o.worker_halo[0], a).PushBack(o.worker_halo[1], a);
          m.AddMember("worker_halo_dbu", halo, a);
        }
        if (!o.color_id.empty()) {
          m.AddMember("color_id", str(o.color_id), a);
        }
      }
      if (p.core_cut && obstacle(o)) {
        m.AddMember("obstacle", true, a);
      }
      if (o.macro && track_pitch > 0) {
        rapidjson::Value obs(rapidjson::kArrayType);
        for (auto rate : o.route_blockage) {
          obs.PushBack(rate, a);
        }
        m.AddMember("blocked_fraction", obs, a);
      }
      if (!o.instance.empty()) {
        m.AddMember("instance", str(o.instance), a);
      }
      if (!o.module.empty() && !o.macro) {
        m.AddMember("template_color", str(qualified(o.module, o.local)), a);
      }
      members.PushBack(m, a);
    }
    if (fixed_macros) {
      v.AddMember("fixed_macros", fixed_macros, a);
    }
    const auto area = [](const Chunk_box& b) { return (b[2] - b[0]) * (b[3] - b[1]); };
    const double usable = (c.region.empty() ? area(c.box) - .5 * c.shared_dbu2
                                            : std::accumulate(c.region.begin(), c.region.end(), 0., [&](double s, const auto& b) { return s + area(b); }))
                          - macros;
    rapidjson::Value ports(rapidjson::kArrayType);
    for (const auto& port : c.ports) {
      rapidjson::Value contact(rapidjson::kObjectType), xy(rapidjson::kArrayType);
      xy.PushBack(port.xy[0], a).PushBack(port.xy[1], a);
      contact.AddMember("net", str(port.net), a)
          .AddMember("net_index", uint64_t(port.net_index), a)
          .AddMember("endpoint_key", port.endpoint_key, a)
          .AddMember("xy_dbu", xy, a);
      if (port.copy_source_net != SIZE_MAX) {
        contact.AddMember("copy_source_net", uint64_t(port.copy_source_net), a);
      }
      if (!port.role.empty()) {
        contact.AddMember("role", str(port.role), a);
      }
      if (auto bit = bus_bits.find(port.net_index); bit != bus_bits.end()) {
        contact.AddMember("bus", str(bit->second.first), a).AddMember("bit", bit->second.second, a);
      }
      ports.PushBack(contact, a);
    }
    rapidjson::Value instances(rapidjson::kArrayType);
    for (const auto& scope : scopes) {
      instances.PushBack(str(scope), a);
    }
    if (c.reference_box) {
      v.AddMember("reference_box_dbu", box(*c.reference_box), a)
          .AddMember("aspect_locked", c.aspect_locked, a)
          .AddMember("shared_dbu2", c.shared_dbu2, a)
          .AddMember("effective_area_dbu2", usable + macros, a);
    }
    if (c.interface_copy) {
      const auto& copy = *c.interface_copy;
      rapidjson::Value result(rapidjson::kObjectType);
      result.AddMember("source", str(copy.source), a)
          .AddMember("requested", str(copy.requested), a)
          .AddMember("orientation", str(copy.orientation), a)
          .AddMember("matching", str(copy.matching), a)
          .AddMember("matched", uint64_t(copy.matched), a)
          .AddMember("source_ports", uint64_t(copy.source_ports), a)
          .AddMember("target_ports", uint64_t(copy.target_ports), a);
      v.AddMember("interface_copy", result, a);
    }
    v.AddMember("incident_pin_hpwl_dbu", c.incident_hpwl, a).AddMember("longest_net_span_dbu", c.longest_span, a);
    if (!c.region.empty()) {
      auto rects = [&](const auto& boxes) {
        rapidjson::Value out(rapidjson::kArrayType);
        for (const auto& b : boxes) {
          out.PushBack(box(b), a);
        }
        return out;
      };
      v.AddMember("region_dbu", rects(c.region), a)
          .AddMember("perimeter_dbu", rects(c.perimeter), a)
          .AddMember("exclusions_dbu", rects(c.exclusions), a)
          .AddMember("worker_box_dbu", box(c.worker_box()), a);
    }
    v.AddMember("instances", instances, a).AddMember("ports", ports, a);
    v.AddMember("id", str(c.id), a)
        .AddMember("partition", str(c.partition), a)
        .AddMember("implementation", str(c.implementation), a)
        .AddMember("implementation_mode", str(c.implementation_mode), a)
        .AddMember("target_aspect", c.target_aspect, a)
        .AddMember("box_dbu", box(c.box), a)
        .AddMember("density", c.density, a)
        // The authored target can differ from the reservation-weighted
        // density of the colors when an individual color overrides it.
        .AddMember("logic_density", logic_reserved > 0 ? cells / logic_reserved : 0., a)
        .AddMember("density_source", str(c.target_source), a)
        .AddMember("reserved_dbu2", c.reserved, a)
        .AddMember("estimated_bytes", c.bytes, a)
        .AddMember("allowance_bytes", c.allowance, a)
        .AddMember("members", members, a);
    if (p.budget && c.bytes > p.budget && c.objects.size() == 1) {
      v.AddMember("oversized_object", str(objects[c.objects.front()].id), a);
    }
    if (usable > 0) {
      v.AddMember("planned_fill", cells / usable, a);
    }
    chunks.PushBack(v, a);
  }
  d.AddMember("chunks", chunks, a);
  return d;
}
}  // namespace livehd::placement
