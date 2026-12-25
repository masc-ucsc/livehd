// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "handoff_pins.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <set>
#include <stdexcept>
#include <tuple>

#include "inou/lefdef/routing_occupancy.hpp"
#include "inou/lefdef/routing_rules.hpp"

namespace livehd::placement {
namespace ph = physical;
std::vector<ph::Terminal> handoff_pins(const ph::Technology& tech, const ph::Floorplan& fp, const std::string& horizontal_layer,
                                       const std::string& vertical_layer) {
  if (tech.layers.at(horizontal_layer).direction != "HORIZONTAL" || tech.layers.at(vertical_layer).direction != "VERTICAL") {
    throw std::invalid_argument("IO handoff requires a horizontal layer followed by a vertical layer");
  }
  return handoff_pins(tech, fp, std::vector<std::string>{horizontal_layer, vertical_layer});
}

std::vector<ph::Terminal> handoff_pins(const ph::Technology& tech, const ph::Floorplan& fp, const std::vector<std::string>& io_layers) {
  if (fp.dbu <= 0 || fp.dbu != tech.dbu || fp.die.empty()) {
    throw std::invalid_argument("IO handoff requires a valid die and matching DBU");
  }
  for (double bound : {fp.die.xl, fp.die.yl, fp.die.xh, fp.die.yh}) {
    if (!std::isfinite(bound) || std::abs(bound) > std::numeric_limits<int32_t>::max()) {
      throw std::invalid_argument("IO die exceeds supported DBU coordinates");
    }
  }
  const auto grid_dbu = ph::explicit_manufacturing_grid_dbu(tech, fp.dbu);
  if (!grid_dbu) {
    throw std::invalid_argument("IO handoff requires an integer manufacturing grid");
  }
  const double grid = *grid_dbu;
  const auto adjustable
      = [](const ph::Terminal& t) { return t.status != ph::Status::FIXED && t.status != ph::Status::LOCKED && t.use != "POWER" && t.use != "GROUND"; };
  auto seed = fp;
  for (auto& t : seed.terminals) {
    if (adjustable(t)) {
      t.shapes.clear();
    }
  }
  // Pin rectangles and their escape stubs only query the selected IO metals.
  auto occupancy = ph::routing_occupancy(tech, seed, fp.dbu, {}, nullptr, ph::Signal_wires::include, {io_layers.begin(), io_layers.end()});
  // Each boundary pin is one rectangle. It cannot create a hole while isolated
  // from existing metal of its own net; keep checking spacing to every other net.
  ph::Technology pin_tech;
  pin_tech.manufacturing_grid = tech.manufacturing_grid;
  pin_tech.clearance_measure = tech.clearance_measure;
  // Crossing tracks may be on a neighbour outside the selected IO layers.
  pin_tech.layers = tech.layers;
  std::set<std::string> hole_rule_layers;
  for (const auto& name : io_layers) {
    auto& layer = pin_tech.layers.at(name);
    if (layer.rules.unsupported.erase("MINENCLOSEDAREA")) {
      hole_rule_layers.insert(name);
    }
  }
  const ph::Signal_metal_rules rules(pin_tech, fp);
  // Name every rule of every IO layer that stands in the way, so one run shows them all.
  std::string refused;
  for (const auto& name : io_layers) {
    auto reason = rules.unusable(name);
    if (const auto& direction = tech.layers.at(name).direction; direction != "HORIZONTAL" && direction != "VERTICAL") {
      reason += std::string(reason.empty() ? "" : "; ") + "missing DIRECTION";
    }
    if (!reason.empty()) {
      refused += (refused.empty() ? "" : ", ") + name + " (" + reason + ")";
    }
  }
  if (!refused.empty()) {
    throw std::invalid_argument("unsupported IO handoff layer: " + refused);
  }
  struct Layer {
    std::string name;
    double width;
    std::array<double, 2> side{};  // length at the low edge (left, bottom) and the high edge (right, top)
    double low, high;              // outermost legal grid edges along the wire
    std::vector<ph::Track> crossings;
    bool has_crossing_tracks = false;
    int64_t clearance;
    bool horizontal;
  };
  std::vector<Layer> layers(io_layers.size());
  // Coincident tracks on different metals are independent pin sites.
  using Site = std::pair<int64_t, size_t>;
  std::array<std::vector<Site>, 2> sites;
  for (size_t i = 0; i < layers.size(); ++i) {
    auto& l = layers[i];
    l.name = io_layers[i];
    const auto& source = tech.layers.at(l.name);
    l.horizontal = source.direction == "HORIZONTAL";
    l.clearance = rules.clearance(l.name).value();
    const auto width = std::max(source.width, source.rules.min_width.value_or(0.)) * fp.dbu;
    const auto area = source.rules.area * fp.dbu * fp.dbu;
    if (!std::isfinite(width) || width <= 0 || !std::isfinite(area) || area < 0) {
      throw std::invalid_argument("invalid IO width/area rule");
    }
    l.width = std::ceil(width / (2 * grid)) * 2 * grid;
    // A via reaches the pin from a crossing track on an adjacent layer. Span at least one pitch
    // of the more closely spaced crossing tracks so there is a landing.
    {
      const auto& stack = tech.routing_layers;
      const auto at = std::find(stack.begin(), stack.end(), l.name);
      double cross = 0;
      std::vector<std::string> crossing;
      for (auto other : {at == stack.begin() || at == stack.end() ? stack.end() : at - 1, at == stack.end() ? stack.end() : at + 1}) {
        if (other == stack.end()) {
          continue;
        }
        const auto found = tech.layers.find(*other);
        if (found == tech.layers.end() || found->second.direction == source.direction) {
          continue;
        }
        crossing.push_back(*other);
        const double pitch = (found->second.direction == "HORIZONTAL" ? found->second.pitch_y : found->second.pitch_x) * fp.dbu;
        if (std::isfinite(pitch) && pitch > 0) {
          cross = cross == 0 ? pitch : std::min(cross, pitch);
        }
      }
      // Tracks can start away from the die edge. Extend each edge pin to the nearest crossing
      // track if its default length leaves less than half a wire width beyond the track.
      l.side.fill(std::max(l.width, cross));
      const double start = l.horizontal ? fp.die.xl : fp.die.yl, end = l.horizontal ? fp.die.xh : fp.die.yh;
      l.low = start + rules.boundary_inset(l.name, std::ceil(start / grid) * grid - start, grid);
      l.high = end - rules.boundary_inset(l.name, end - std::floor(end / grid) * grid, grid);
      const double margin = l.width / 2;
      double nearest_low = l.high, nearest_high = l.low;
      for (const auto& track : fp.tracks) {
        if (track.axis != (l.horizontal ? "X" : "Y") || !std::ranges::contains(crossing, track.layer)) {
          continue;
        }
        l.has_crossing_tracks = true;
        if (!track.supported()) {
          continue;
        }
        const auto& other = tech.layers.at(track.layer);
        const double half = std::ceil(std::max(other.width, other.rules.min_width.value_or(0.)) * fp.dbu / (2 * grid)) * grid;
        const double inset = rules.boundary_strip(track.layer) + half;
        const auto lo = std::max(l.low + margin, start + inset), hi = std::min(l.high - margin, end - inset);
        if (lo > hi) {
          continue;
        }
        const auto [first, last] = track.index_range(lo, hi);
        if (first > last) {
          continue;
        }
        auto& clipped = l.crossings.emplace_back(track);
        clipped.start += first * track.step;
        clipped.count = last - first + 1;
        nearest_low = std::min(nearest_low, double(clipped.start));
        nearest_high = std::max(nearest_high, double(track.start + last * track.step));
      }
      if (!l.crossings.empty()) {
        l.side[0] = std::max(l.side[0], nearest_low + margin - l.low);
        l.side[1] = std::max(l.side[1], l.high - nearest_high + margin);
      }
      for (auto& length : l.side) {
        // Without a legal length the area alone decides here, and the check of each pin reports the rule.
        length = rules.wire_length(l.name, l.width, length, 2 * grid).value_or(rules.minimum_area_length(l.name, l.width, length, 2 * grid));
      }
    }
    auto& tracks = sites[l.horizontal ? 0 : 1];
    const size_t start = tracks.size();
    for (const auto& track : fp.tracks) {
      if (track.layer != l.name || track.axis != (l.horizontal ? "Y" : "X")) {
        continue;
      }
      if (track.mask || track.same_mask || track.count <= 0 || track.step <= 0
          || std::abs(double(track.start)) > double(std::numeric_limits<int64_t>::max() / 4)
          || double(track.count - 1) * track.step > double(std::numeric_limits<int64_t>::max() / 4)
          || double(track.start) + double(track.count - 1) * track.step > double(std::numeric_limits<int64_t>::max() / 2)) {
        throw std::invalid_argument("unsupported IO track pattern");
      }
      const auto low = (l.horizontal ? fp.die.yl : fp.die.xl) + l.width / 2;
      const auto high = (l.horizontal ? fp.die.yh : fp.die.xh) - l.width / 2;
      for (int64_t n = 0; n < track.count; ++n) {
        const auto position = track.start + n * track.step;
        if (position >= low && position <= high) {
          tracks.emplace_back(position, i);
        }
      }
    }
    if (tracks.size() == start) {
      throw std::invalid_argument("no literal preferred tracks for IO layer " + l.name);
    }
  }
  for (auto& tracks : sites) {
    if (tracks.empty()) {
      throw std::invalid_argument("IO handoff requires horizontal and vertical layers");
    }
    std::ranges::sort(tracks);
    tracks.erase(std::unique(tracks.begin(), tracks.end()), tracks.end());
  }
  struct Pin {
    size_t index, edge;
    int64_t coordinate;
  };
  std::vector<Pin> pins;
  for (size_t i = 0; i < fp.terminals.size(); ++i) {
    const auto& t = fp.terminals[i];
    if (!adjustable(t)) {
      continue;
    }
    const std::array<double, 4> distance = {std::abs(t.x - fp.die.xl), std::abs(t.x - fp.die.xh), std::abs(t.y - fp.die.yl), std::abs(t.y - fp.die.yh)};
    const size_t edge = std::min_element(distance.begin(), distance.end()) - distance.begin();
    pins.push_back({i, edge, edge < 2 ? t.y : t.x});
  }
  std::sort(pins.begin(), pins.end(), [&](const auto& a, const auto& b) {
    return std::tie(a.edge, a.coordinate, fp.terminals[a.index].name) < std::tie(b.edge, b.coordinate, fp.terminals[b.index].name);
  });
  // left/right pins: how far inward the stub must run clear of supply metal (about one placement tile: five rows)
  double stub_reach = 0;
  if (!fp.rows.empty()) {
    if (const auto site = tech.sites.find(fp.rows.front().site); site != tech.sites.end()) {
      stub_reach = 5 * std::round(site->second.height * fp.dbu / grid) * grid;
    }
  }
  std::set<std::string> supply;
  for (const auto& net : fp.special_nets) {
    supply.insert(net.name);
  }
  auto result = fp.terminals;
  std::array<std::vector<bool>, 4> occupied;
  for (size_t edge = 0; edge < occupied.size(); ++edge) {
    occupied[edge].resize(sites[edge < 2 ? 0 : 1].size());
  }
  std::array<double, 4> previous;
  previous.fill(-std::numeric_limits<double>::infinity());
  // Place one pin on `edge` at the track nearest `coordinate` along it. `ordered`: past the previous pin of the edge
  // (the first pass keeps the pins of an edge in their order); otherwise any track that is still legal.
  const auto place = [&](const Pin& pin, size_t edge, int64_t coordinate, bool ordered, std::string& reason) {
    auto& t = result[pin.index];
    const bool horizontal = edge < 2;
    const auto& tracks = sites[horizontal ? 0 : 1];
    auto right = std::ranges::lower_bound(tracks, coordinate, {}, &Site::first) - tracks.begin();
    auto left = right - 1;
    while (left >= 0 || right < static_cast<std::ptrdiff_t>(tracks.size())) {
      const bool take_left = left >= 0
                             && (right == static_cast<std::ptrdiff_t>(tracks.size())
                                 || std::abs(double(tracks[left].first) - coordinate) <= std::abs(double(tracks[right].first) - coordinate));
      const auto site = take_left ? left-- : right++;
      const auto [coord, layer] = tracks[site];
      if (occupied[edge][site] || (ordered && coord < previous[edge])) {
        continue;
      }
      const auto& l = layers[layer];
      if (l.has_crossing_tracks && l.crossings.empty()) {
        reason = "no unblocked crossing track";
        continue;
      }
      const double length = l.side[edge == 1 || edge == 3 ? 1 : 0];
      const double width = horizontal ? length : l.width, height = horizontal ? l.width : length;
      if (width > fp.die.xh - fp.die.xl || height > fp.die.yh - fp.die.yl) {
        if (layers.size() == 2) {
          throw std::invalid_argument("IO rectangle does not fit die");
        }
        reason = "IO rectangle does not fit die";
        continue;
      }
      const double xl = horizontal ? l.low + width / 2 : std::ceil((fp.die.xl + width / 2) / grid) * grid;
      const double xh = horizontal ? l.high - width / 2 : std::floor((fp.die.xh - width / 2) / grid) * grid;
      const double yl = horizontal ? std::ceil((fp.die.yl + height / 2) / grid) * grid : l.low + height / 2;
      const double yh = horizontal ? std::floor((fp.die.yh - height / 2) / grid) * grid : l.high - height / 2;
      if (xl > xh || yl > yh) {
        if (layers.size() == 2) {
          throw std::invalid_argument("IO rectangle has no manufacturing-grid origin inside die");
        }
        reason = "IO rectangle has no manufacturing-grid origin inside die";
        continue;
      }
      // the first pass keeps the pin's own distance to its edge; a spilled pin sits on the edge it moves to
      const double low = horizontal ? xl : yl, high = horizontal ? xh : yh;
      const double outer = edge == 0 || edge == 2 ? low : high;
      double center = ordered ? std::clamp(std::round((horizontal ? t.x : t.y) / grid) * grid, low, high) : outer;
      // A requested inset can move the pin off the crossing used to size it.
      const double reach = (length - l.width) / 2;
      if (center != outer && !l.crossings.empty() && std::ranges::none_of(l.crossings, [&](const auto& track) {
            const auto [first, last] = track.index_range(center - reach, center + reach);
            return first <= last;
          })) {
        center = outer;
      }
      const double x = horizontal ? center : coord, y = horizontal ? coord : center;
      const ph::Shape shape{
          l.name, {x - width / 2, y - height / 2, x + width / 2, y + height / 2}
      };
      auto check = rules.rectangle(shape);
      if (!check.legal) {
        reason = check.reason;
        continue;
      }
      if (hole_rule_layers.contains(l.name)) {
        const auto contacts = occupancy.query(l.name, shape.rect, *grid_dbu);
        if (std::ranges::any_of(contacts, [&](auto id) { return occupancy.at(id).net == t.net; })) {
          reason = "existing same-net metal at a boundary pin with an enclosed-area rule";
          continue;
        }
      }
      for (auto id : occupancy.query(l.name, shape.rect, l.clearance, t.net)) {
        check = rules.spacing(shape, occupancy.at(id).shape);
        if (!check.legal) {
          break;
        }
      }
      if (!check.legal) {
        reason = check.reason;
        continue;
      }
      if (horizontal && stub_reach > 0) {
        // the pin's stub runs inward on this track: its first stretch must clear the supply metal (the power grid's
        // via landings sit on every rail row near the edge), or the router can never reach the pin on this track
        const double inward = edge == 0 ? 1 : -1;
        const double from = x, to = x + inward * stub_reach;
        const ph::Shape stub{
            l.name, {std::min(from, to), y - l.width / 2, std::max(from, to), y + l.width / 2}
        };
        for (auto id : occupancy.query(l.name, stub.rect, l.clearance, t.net)) {
          const auto& other = occupancy.at(id);
          if (supply.contains(other.net) && !rules.spacing(stub, other.shape).legal) {
            check = {false, "supply metal along the pin's stub"};
            reason = check.reason;
            break;
          }
        }
        if (!check.legal) {
          continue;
        }
      }
      occupied[edge][site] = true;
      occupancy.insert({shape, t.net});
      t.x = std::llround(x);
      t.y = std::llround(y);
      t.orientation = ph::Orientation::N;
      t.status = ph::Status::PLACED;
      t.shapes = {
          {l.name, {-width / 2, -height / 2, width / 2, height / 2}}
      };
      if (ordered) {
        previous[edge] = coord;
      }
      return true;
    }
    return false;
  };
  std::vector<std::pair<Pin, std::string>> spilled;
  for (const auto& pin : pins) {
    std::string reason = "tracks exhausted";
    if (!place(pin, pin.edge, pin.coordinate, true, reason)) {
      spilled.emplace_back(pin, reason);
    }
  }
  // Supply metal and spacing can exhaust an edge's tracks. Retry spilled pins on their own edge first,
  // then on the other edges in order of distance.
  for (const auto& [pin, why] : spilled) {
    const auto& t = result[pin.index];
    const std::array<double, 4> distance = {std::abs(t.x - fp.die.xl), std::abs(t.x - fp.die.xh), std::abs(t.y - fp.die.yl), std::abs(t.y - fp.die.yh)};
    std::array<size_t, 4> edges{0, 1, 2, 3};
    std::stable_sort(edges.begin(), edges.end(),
                     [&](size_t a, size_t b) { return std::make_pair(a != pin.edge, distance[a]) < std::make_pair(b != pin.edge, distance[b]); });
    bool found = false;
    std::string reason = why;
    for (const auto edge : edges) {
      std::string edge_reason;
      if (place(pin, edge, std::llround(edge < 2 ? t.y : t.x), false, edge_reason)) {
        found = true;
        break;
      }
    }
    if (!found) {
      throw std::invalid_argument("no legal IO handoff slot for " + t.name + ": " + reason);
    }
  }
  return result;
}
}  // namespace livehd::placement
