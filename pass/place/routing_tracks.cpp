// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "routing_tracks.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <map>
#include <regex>
#include <sstream>
#include <stdexcept>

#include "inou/lefdef/tech_profile.hpp"

namespace livehd::placement {
namespace {
struct Io_tracks {
  bool known = false;
  std::vector<double> positions;
};
Io_tracks io_tracks(const physical::Floorplan& fp, std::string_view layer, std::string_view axis, double half, bool endpoints_only = false) {
  Io_tracks result;
  const double lo = (axis == "X" ? fp.die.xl : fp.die.yl) + half;
  const double hi = (axis == "X" ? fp.die.xh : fp.die.yh) - half;
  for (const auto& track : fp.tracks) {
    if (track.layer != layer || track.axis != axis) {
      continue;
    }
    result.known = true;
    if (track.step <= 0 || track.count <= 0) {
      throw std::invalid_argument("IO routing tracks need positive count and step");
    }
    const double first = std::max(0.0, std::ceil((lo - track.start) / track.step));
    const double last = std::min(double(track.count - 1), std::floor((hi - track.start) / track.step));
    if (first > last) {
      continue;
    }
    if (endpoints_only) {
      result.positions.push_back(track.start + first * track.step);
      result.positions.push_back(track.start + last * track.step);
      continue;
    }
    if (result.positions.size() + (last - first + 1) > 1000000) {
      throw std::invalid_argument("IO routing track census exceeds one million positions");
    }
    for (double i = first; i <= last; ++i) {
      result.positions.push_back(track.start + i * track.step);
    }
  }
  std::sort(result.positions.begin(), result.positions.end());
  result.positions.erase(std::unique(result.positions.begin(), result.positions.end()), result.positions.end());
  if (result.known && result.positions.empty()) {
    throw std::invalid_argument("IO routing tracks do not fit inside the die on layer " + std::string(layer));
  }
  return result;
}
}  // namespace

std::vector<std::pair<double, double>> io_perimeter_slots(const physical::Technology& tech, const physical::Floorplan& fp, std::string_view layer, double pitch,
                                                          std::string_view vertical_layer, const Io_slot_spacing& spacing) {
  const std::vector<Io_bank> banks{
      {std::string(vertical_layer.empty() ? layer : vertical_layer),  true},
      {                                          std::string(layer), false}
  };
  std::vector<std::pair<double, double>> result;
  for (const auto& slot : io_track_slots(tech, fp, banks, pitch, false, spacing)) {
    result.emplace_back(slot.x, slot.y);
  }
  return result;
}

void Io_slot::install(physical::Terminal& t) const {
  t.x = std::llround(x);
  t.y = std::llround(y);
  if (!layer.empty()) {
    t.shapes = {
        {layer, {-half, -half, half, half}}
    };
  }
}

std::vector<Io_slot> io_track_slots(const physical::Technology& tech, const physical::Floorplan& fp, const std::vector<Io_bank>& banks, double pitch,
                                    bool require_tracks, const Io_slot_spacing& spacing) {
  if (!std::isfinite(pitch) || pitch <= 0) {
    throw std::invalid_argument("IO slot pitch must be positive and finite");
  }
  if (!(spacing.min_tracks >= 1) || !(spacing.corner_tracks >= 0) || !(spacing.corner_cap >= 0) || !(spacing.spread_dbu >= 0)
      || !std::isfinite(spacing.min_tracks + spacing.corner_tracks + spacing.corner_cap + spacing.spread_dbu)) {
    throw std::invalid_argument("IO slot spacing must be finite, with at least one track between pins");
  }
  std::vector<Io_slot> slots;
  for (const auto& [slot_layer, x] : banks) {
    const auto* axis = x ? "X" : "Y";
    const double lo = x ? fp.die.xl : fp.die.yl, hi = x ? fp.die.xh : fp.die.yh;
    const auto found = tech.layers.find(std::string(slot_layer));
    const double half = found == tech.layers.end() ? 0 : std::max(1.0, std::round(found->second.width * tech.dbu / 2));
    auto grid = io_tracks(fp, slot_layer, axis, half);
    if (!grid.known) {
      if (require_tracks) {
        throw std::invalid_argument("synth.route.io_layers needs preferred routing tracks on " + slot_layer);
      }
      for (double v = lo + pitch / 2; v < hi; v += pitch) {
        grid.positions.push_back(v);
      }
    }
    // The track step of this edge's layer: the smallest gap between distinct tracks (else the site pitch).
    double step = pitch;
    if (grid.known && grid.positions.size() > 1) {
      double smallest = std::numeric_limits<double>::infinity();
      for (size_t i = 1; i < grid.positions.size(); ++i) {
        if (const double gap = grid.positions[i] - grid.positions[i - 1]; gap > 0) {
          smallest = std::min(smallest, gap);
        }
      }
      if (std::isfinite(smallest)) {
        step = smallest;
      }
    }
    const double min_gap = spacing.min_tracks == 1 && spacing.spread_dbu == 0 ? pitch : std::max({pitch, spacing.min_tracks * step, spacing.spread_dbu}) - 1e-9;
    double corner = spacing.corner_tracks * step;
    if (spacing.corner_cap > 0) {
      corner = std::min(corner, spacing.corner_cap);
    }
    double previous = -std::numeric_limits<double>::infinity();
    for (double v : grid.positions) {
      if (v - previous < min_gap || v < lo + corner || v > hi - corner) {
        continue;
      }
      previous = v;
      slots.emplace_back(x ? v : fp.die.xl, x ? fp.die.yl : v, slot_layer, half);
      slots.emplace_back(x ? v : fp.die.xh, x ? fp.die.yh : v, slot_layer, half);
    }
  }
  return slots;
}

void shape_io_perimeter_pins(physical::Floorplan& fp, const physical::Technology* pin_rules) {
  std::map<std::pair<std::string, double>, std::pair<Io_tracks, Io_tracks>> grids;
  const double grid = pin_rules ? physical::explicit_manufacturing_grid_dbu(*pin_rules, fp.dbu).value_or(1) : 1;
  for (auto& terminal : fp.terminals) {
    if (!movable_io(terminal)) {
      continue;
    }
    for (auto& shape : terminal.shapes) {
      const bool side = terminal.x == fp.die.xl || terminal.x == fp.die.xh;
      const double half = (side ? shape.rect.yh - shape.rect.yl : shape.rect.xh - shape.rect.xl) / 2;
      const auto key = std::make_pair(shape.layer, half);
      auto it = grids.find(key);
      if (it == grids.end()) {
        // Pin metal only needs to reach the closest perpendicular track to each edge.
        it = grids.emplace(key, std::make_pair(io_tracks(fp, shape.layer, "X", half, true), io_tracks(fp, shape.layer, "Y", half, true))).first;
      }
      const auto& [xs, ys] = it->second;
      double length = 2 * half;
      if (pin_rules && length > 0) {
        // A port with no internal loads has only its terminal metal to satisfy AREA and MINSIZE.
        const auto& rules = pin_rules->layers.at(shape.layer).rules;
        double required = rules.area * fp.dbu * fp.dbu / length;
        double shortest = std::numeric_limits<double>::infinity();
        for (const auto& size : rules.min_size) {
          if (std::min(size[0], size[1]) * fp.dbu <= length + 1e-9) {
            shortest = std::min(shortest, std::max(size[0], size[1]) * fp.dbu);
          }
        }
        if (!rules.min_size.empty() && !std::isfinite(shortest)) {
          throw std::invalid_argument("IO pin width cannot meet MINSIZE on layer " + shape.layer);
        }
        if (std::isfinite(shortest)) {
          required = std::max(required, shortest);
        }
        length = std::max(length, std::ceil(required / grid - 1e-9) * grid);
        if (length > (side ? fp.die.xh - fp.die.xl : fp.die.yh - fp.die.yl)) {
          throw std::invalid_argument("IO pin minimum length exceeds the die on layer " + shape.layer);
        }
      }
      if (terminal.x == fp.die.xl) {
        const double reach = xs.known ? xs.positions.front() - terminal.x + half : 2 * half;
        shape.rect = {0, -half, std::max(length, reach), half};
      } else if (terminal.x == fp.die.xh) {
        const double reach = xs.known ? terminal.x - xs.positions.back() + half : 2 * half;
        shape.rect = {-std::max(length, reach), -half, 0, half};
      } else if (terminal.y == fp.die.yl) {
        const double reach = ys.known ? ys.positions.front() - terminal.y + half : 2 * half;
        shape.rect = {-half, 0, half, std::max(length, reach)};
      } else if (terminal.y == fp.die.yh) {
        const double reach = ys.known ? terminal.y - ys.positions.back() + half : 2 * half;
        shape.rect = {-half, -std::max(length, reach), half, 0};
      }
    }
  }
}

Track_lattice imported_tracks(const physical::Floorplan& fp, std::string_view layer, bool x) {
  Track_lattice result;
  for (const auto& track : fp.tracks) {
    if (track.layer == layer && track.axis == (x ? "X" : "Y")) {
      result.imported = true;
      if (track.step > 0 && track.count > 0) {
        result.patterns.push_back({track.start, track.step, track.count});
      }
    }
  }
  return result;
}

Track_pattern lef_track_pattern(const physical::Technology& tech, const physical::Layer& layer, bool x) {
  return {std::llround((x ? layer.offset_x : layer.offset_y) * tech.dbu), std::llround((x ? layer.pitch_x : layer.pitch_y) * tech.dbu),
          std::numeric_limits<int32_t>::max()};
}

namespace {
void append_axis(const physical::Technology& tech, const physical::Floorplan& fp, const std::string& layer, bool x, int64_t offset, int64_t pitch,
                 std::vector<physical::Track>& tracks) {
  const double half_width = tech.layers.at(layer).width * tech.dbu / 2;
  const double lo = x ? fp.die.xl : fp.die.yl, hi = x ? fp.die.xh : fp.die.yh;
  // Keep the full wire inside the die, preserving the requested phase.
  const double skip = std::max(0.0, std::ceil((half_width - offset) / pitch));
  const double first = lo + offset + skip * pitch;
  const double count = std::floor((hi - half_width - first) / pitch) + 1;
  if (!std::isfinite(first) || !std::isfinite(count) || count < 1 || count > std::numeric_limits<int32_t>::max() || std::abs(first - std::round(first)) > 1e-7
      || std::abs(first) > double(std::numeric_limits<int64_t>::max() / 4)) {
    throw std::invalid_argument("track grid does not fit the die or DBU range on layer " + layer);
  }
  physical::Track track{x ? "X" : "Y", layer, std::llround(first), std::llround(count), pitch};
  if (std::ranges::find(tracks, track) == tracks.end()) {  // grids that interleave on one axis repeat the other
    tracks.push_back(std::move(track));
  }
}
void append_grid(const physical::Technology& tech, const physical::Floorplan& fp, const std::string& layer, int64_t x_offset, int64_t x_pitch, int64_t y_offset,
                 int64_t y_pitch, std::vector<physical::Track>& tracks) {
  append_axis(tech, fp, layer, true, x_offset, x_pitch, tracks);
  append_axis(tech, fp, layer, false, y_offset, y_pitch, tracks);
}

// The positions of the tracks that repeat in every cell row: `first` from its lower and upper edge and `pitch` apart between
// them. Space without rows continues the row below it, or the lowest one. Empty when no row is as high as such tracks ask.
std::vector<int64_t> row_tracks(const physical::Technology& tech, const physical::Floorplan& fp, int64_t first, int64_t pitch, double half_width) {
  std::map<int64_t, int64_t> rows;  // height by lower edge
  for (const auto& row : fp.rows) {
    const auto site = tech.sites.find(row.site);
    const int64_t height = site == tech.sites.end() ? 0 : std::llround(site->second.height * fp.dbu);
    if (height >= 2 * first && (height - 2 * first) % pitch == 0) {
      const auto it = rows.emplace(row.y, height).first;
      it->second = std::min(it->second, height);
    }
  }
  std::vector<int64_t> found;
  const auto stack = [&](int64_t low, int64_t height, double limit) {  // rows of one height from `low` on, tracks up to the limit
    for (; low + first <= limit; low += height) {
      for (int64_t at = low + first; at <= low + height - first && at <= limit; at += pitch) {
        if (at >= fp.die.yl + half_width) {
          found.push_back(at);
        }
      }
    }
  };
  for (auto row = rows.begin(); row != rows.end();) {
    const auto [low, height] = *row;
    if (row == rows.begin()) {
      stack(low - height * std::max<int64_t>(0, std::ceil((low - fp.die.yl) / height)), height, low - first);
    }
    do {  // a row that starts inside this one has the same tracks or none
      ++row;
    } while (row != rows.end() && row->first < low + height);
    stack(low, height, row == rows.end() ? fp.die.yh - half_width : row->first - first);
  }
  return found;
}
// Sorted track positions as lattices of one step, the period in which they repeat: users add up the densities of lattices of
// equal step. Without a period each position is a lattice of its own.
void append_lattices(const std::string& layer, const std::vector<int64_t>& at, std::vector<physical::Track>& tracks) {
  constexpr size_t longest = 256;
  const auto repeats = [&](size_t period) {
    for (size_t i = period; i < at.size(); ++i) {
      if (at[i] - at[i - period] != at[period] - at[0]) {
        return false;
      }
    }
    return true;
  };
  size_t period = 1;
  while (period <= longest && 2 * period <= at.size() && !repeats(period)) {
    ++period;
  }
  int64_t step = at.back() - at.front() + 1;
  if (period <= longest && 2 * period <= at.size()) {
    step = at[period] - at[0];
  } else {
    period = at.size();
  }
  for (size_t i = 0; i < period; ++i) {
    tracks.push_back({"Y", layer, at[i], int64_t((at.size() - i + period - 1) / period), step});
  }
}
}  // namespace

std::vector<std::string> apply_default_routing_tracks(const physical::Technology& tech, physical::Floorplan& fp, bool lef_grid) {
  std::vector<std::string> off_rows;
  if (!fp.tracks.empty()) {
    return off_rows;
  }
  const auto* profile = tech.policy.get();
  if (fp.dbu <= 0 || fp.dbu != tech.dbu || fp.die.xh <= fp.die.xl || fp.die.yh <= fp.die.yl) {
    if (!profile || profile->routing_grids.empty()) {
      return off_rows;
    }
    throw std::invalid_argument("routing tracks require a finite die with matching technology DBU");
  }
  if ((!profile || profile->routing_grids.empty()) && !lef_grid) {
    return off_rows;
  }
  if (!profile || profile->routing_grids.empty()) {
    // No registered platform: the grid is what the technology LEF states, as OpenROAD's make_tracks does without a
    // tracks file. Each routing layer gets a lattice on both axes at its PITCH from its OFFSET (half a pitch when the
    // LEF has none), or tracks at fixed places of every cell row. A layer whose pitch is not a whole number of database
    // units is left out.
    std::vector<physical::Track> tracks;
    for (const auto& name : tech.routing_layers) {
      const auto found = tech.layers.find(name);
      if (found == tech.layers.end()) {
        continue;
      }
      const auto& layer = found->second;
      if (layer.pitch_x <= 0 || layer.pitch_y <= 0 || layer.width <= 0) {
        continue;
      }
      const auto whole = [&](double um) { return std::abs(um * fp.dbu - std::llround(um * fp.dbu)) < 1e-7; };
      const double ox = layer.has_offset ? layer.offset_x : layer.pitch_x / 2, oy = layer.has_offset ? layer.offset_y : layer.pitch_y / 2;
      const auto px = std::llround(layer.pitch_x * fp.dbu), py = std::llround(layer.pitch_y * fp.dbu);
      if (!whole(layer.pitch_x) || !whole(layer.pitch_y) || px <= 0 || py <= 0) {
        continue;
      }
      const bool follow_rows = layer.first_last_pitch > 0 && layer.direction == "HORIZONTAL";
      const auto first = std::llround(layer.first_last_pitch * fp.dbu);
      if (follow_rows && first > 0 && whole(layer.first_last_pitch)) {
        // The row edges set the Y offset. An odd pitch can put the unused half-pitch offset between database units.
        const auto rows = row_tracks(tech, fp, first, py, layer.width * fp.dbu / 2);
        if (!rows.empty()) {
          if (whole(ox)) {
            append_axis(tech, fp, name, true, std::llround(ox * fp.dbu), px, tracks);
          }
          append_lattices(name, rows, tracks);
          continue;
        }
      }
      if (whole(ox) && whole(oy)) {
        if (follow_rows) {
          off_rows.push_back(name);
        }
        append_grid(tech, fp, name, std::llround(ox * fp.dbu), px, std::llround(oy * fp.dbu), py, tracks);
      }
    }
    fp.tracks = std::move(tracks);
    return off_rows;
  }
  const auto dbu = [&](double um) {
    const auto n = std::llround(um * fp.dbu);
    if (std::abs(um * fp.dbu - n) > 1e-7) {
      throw std::invalid_argument("platform routing tracks are not representable in floorplan DBU");
    }
    return n;
  };
  std::vector<physical::Track> tracks;
  for (const auto& g : profile->routing_grids) {
    if (tech.layers.contains(g.layer)) {
      append_grid(tech, fp, g.layer, dbu(g.x_offset), dbu(g.x_pitch), dbu(g.y_offset), dbu(g.y_pitch), tracks);
    }
  }
  fp.tracks = std::move(tracks);
  return off_rows;
}

void apply_routing_tracks(const physical::Technology& tech, physical::Floorplan& fp, std::string_view input) {
  if (fp.dbu <= 0 || fp.dbu != tech.dbu || fp.die.xh <= fp.die.xl || fp.die.yh <= fp.die.yl) {
    throw std::invalid_argument("routing tracks require a finite die with matching technology DBU");
  }
  auto data = std::regex_replace(std::string(input), std::regex("\\\\\r?\n"), " ");
  std::istringstream lines(data);
  std::vector<physical::Track> tracks;
  unsigned line_number = 0;
  for (std::string line; std::getline(lines, line);) {
    ++line_number;
    const auto fail = [&](const std::string& why) { throw std::invalid_argument("routing tracks line " + std::to_string(line_number) + ": " + why); };
    if (auto comment = line.find('#'); comment != std::string::npos) {
      line.resize(comment);
    }
    std::istringstream words(line);
    std::string command, layer;
    if (!(words >> command)) {
      continue;
    }
    if (command != "make_tracks" || !(words >> layer) || !tech.layers.contains(layer)) {
      fail("expected literal make_tracks followed by a known LEF layer");
    }
    std::map<std::string, int64_t> values;
    for (std::string key, value; words >> key;) {
      if ((key != "-x_offset" && key != "-y_offset" && key != "-x_pitch" && key != "-y_pitch") || !(words >> value) || values.contains(key)) {
        fail("expected each offset/pitch option once with a numeric literal");
      }
      char* end = nullptr;
      const double um = std::strtod(value.c_str(), &end);
      const double dbu = um * tech.dbu;
      if (end == value.c_str() || *end || !std::isfinite(dbu) || dbu < 0 || dbu > double(std::numeric_limits<int32_t>::max())
          || std::abs(dbu - std::round(dbu)) > 1e-7) {
        fail("offset/pitch must be a nonnegative literal representable in DBU");
      }
      values.emplace(key, std::llround(dbu));
    }
    if (values.size() != 4 || values.at("-x_pitch") == 0 || values.at("-y_pitch") == 0) {
      fail("supply all four offset/pitch options with positive pitches");
    }
    append_grid(tech, fp, layer, values.at("-x_offset"), values.at("-x_pitch"), values.at("-y_offset"), values.at("-y_pitch"), tracks);
  }
  if (tracks.empty()) {
    throw std::invalid_argument("routing tracks file contains no make_tracks data");
  }
  fp.tracks = std::move(tracks);
}
}  // namespace livehd::placement
