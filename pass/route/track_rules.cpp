// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "track_rules.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <span>

namespace livehd::routing {
namespace ph = physical;
namespace {
constexpr int kFarthestTrack = 8;
constexpr int kProbes = 1024;  // distances tried per kind of pair; coarser steps round up
class Probe {
  const ph::Signal_metal_rules& rules_;
  const Wire_grid& grid_;
  int64_t step_ = 1;

public:
  int64_t unit = 1;
  // No rule looks farther than `reach` along the wires. `endless` wires run beside each other for longer than any table asks.
  int64_t reach = 0, endless = 0;
  Probe(const ph::Signal_metal_rules& rules, const Wire_grid& grid, int64_t clearance) : rules_(rules), grid_(grid), unit(std::max(1, grid.grid)) {
    step_ = std::max(unit, (clearance / kProbes + unit - 1) / unit * unit);
    reach = (clearance / step_ + 2) * step_;
    endless = std::max<int64_t>(200 * grid.dbu, 16 * reach);
  }
  int64_t step() const { return step_; }
  // The smallest distance in [from, to] from which on every larger one is legal. More than `to` when that one is not.
  int64_t smallest(int64_t from, int64_t to, const std::function<bool(int64_t)>& legal) const {
    for (int64_t distance = to; distance >= from; distance -= step_) {
      if (!legal(distance)) {
        return distance + step_;
      }
    }
    return from;
  }
  // The wire from `lo` to `hi` this many tracks away from track 0.
  ph::Shape wire(int track, int64_t lo, int64_t hi) const {
    const double low = double(track) * grid_.pitch, high = low + grid_.width;
    ph::Shape out{
        grid_.layer, grid_.horiz ? ph::Rect{double(lo),        low, double(hi),       high}
           : ph::Rect{       low, double(lo),       high, double(hi)}
    };
    out.obstruction_rule.mask = grid_.masks > 1 ? track % grid_.masks + 1 : 0;
    return out;
  }
  // The rule that the two wires break; empty when they are legal.
  std::string broken(const ph::Shape& a, const ph::Shape& b) const { return reason(rules_.spacing(a, b)); }
  // The same for the pads of two vias, or a pad and a wire, each with the wire it is part of.
  std::string broken(const std::array<ph::Shape, 2>& a, const std::array<ph::Shape, 2>& b) const {
    return reason(rules_.spacing_with_union(a[0], b[0], a, b, false));
  }

private:
  static std::string reason(const ph::Rule_check& check) { return check.legal ? std::string{} : check.reason.empty() ? "metal spacing" : check.reason; }
};
}  // namespace
Track_rules track_rules(const ph::Signal_metal_rules& rules, const Wire_grid& grid) {
  Track_rules out;
  const auto clearance = rules.clearance(grid.layer);
  if (!clearance || grid.width <= 0) {
    return out;
  }
  const Probe probe(rules, grid, *clearance);
  const int64_t unit = probe.unit, reach = probe.reach, endless = probe.endless;
  const std::array<int64_t, 2> lengths{endless, std::max<int64_t>(grid.shortest, grid.width)};
  using Lengths = std::span<const int64_t>;
  // The smallest distance from which on every larger one is legal, for wires of every pair of lengths.
  const auto smallest = [&](Lengths of, int64_t from, const std::function<bool(int64_t, int64_t, int64_t)>& legal) {
    int64_t need = from;
    for (const auto a : of) {
      for (const auto b : of) {
        need = probe.smallest(need, reach, [&](int64_t distance) { return legal(a, b, distance); });
      }
    }
    return int(need);
  };
  out.ends = smallest(lengths, 0, [&](int64_t a, int64_t b, int64_t gap) { return probe.broken(probe.wire(0, -a, 0), probe.wire(0, gap, gap + b)).empty(); });
  if (grid.pitch <= 0) {
    return out;
  }
  if (const auto rule = probe.broken(probe.wire(0, -endless, 0), probe.wire(1, -2 * endless, endless)); !rule.empty()) {
    out.broken.push_back(rule + " between a line end and a wire on the next track");
  } else {
    out.facing
        = smallest(lengths, 0, [&](int64_t a, int64_t b, int64_t gap) { return probe.broken(probe.wire(0, -a, 0), probe.wire(1, gap, gap + b)).empty(); });
    // The second wire ends `apart` beyond the first; both orders of the lengths are tried. A short wire that is beside
    // the other for less than the overlap faces it with its other end, which is not about this distance.
    const auto measure_step = [&](Lengths of) {
      out.step = smallest(of, unit, [&](int64_t a, int64_t b, int64_t apart) {
        return b - apart < out.overlap || probe.broken(probe.wire(0, -a, 0), probe.wire(1, apart - b, apart)).empty();
      });
      if (out.step <= unit) {
        out.step = 0;
      }
    };
    // Between long wires the two distances do not mix. A short wire past another by most of its length also has ends that
    // point the same way near each other: what the step already forbids does not count for the overlap.
    measure_step(Lengths(lengths).first(1));
    out.overlap = smallest(lengths, unit, [&](int64_t a, int64_t b, int64_t past) {
      return past >= std::min(a, b) || std::min(std::abs(a - past), std::abs(b - past)) < out.step
             || probe.broken(probe.wire(0, -a, 0), probe.wire(1, -past, b - past)).empty();
    });
    if (out.overlap <= unit) {
      out.overlap = 1;
    }
    measure_step(lengths);
    out.level = std::ranges::all_of(lengths, [&](int64_t a) {
      return std::ranges::all_of(lengths, [&](int64_t b) { return probe.broken(probe.wire(0, -a, 0), probe.wire(1, -b, 0)).empty(); });
    });
  }
  // The router looks at the neighbouring tracks only.
  const auto lateral = rules.lateral_reach(grid.layer).value_or(0);
  for (int track = 2; track <= kFarthestTrack && int64_t(track) * grid.pitch - grid.width < lateral; ++track) {
    std::string rule = probe.broken(probe.wire(0, -endless, 0), probe.wire(track, -2 * endless, endless));
    for (int64_t offset = -reach; rule.empty() && offset <= reach; offset += probe.step()) {
      rule = probe.broken(probe.wire(0, -endless, 0), probe.wire(track, offset, offset + endless));
      if (rule.empty()) {
        rule = probe.broken(probe.wire(0, -endless, 0), probe.wire(track, offset - endless, offset));
      }
    }
    if (!rule.empty()) {
      out.broken.push_back(rule + " between wires " + std::to_string(track) + " tracks apart");
      break;
    }
  }
  return out;
}
Pad_rules pad_rules(const ph::Signal_metal_rules& rules, const Wire_grid& grid, std::span<const ph::Rect> pads, int ext) {
  Pad_rules out;
  const auto clearance = rules.clearance(grid.layer);
  const auto lateral = rules.lateral_reach(grid.layer).value_or(0);
  if (!clearance || grid.width <= 0 || grid.pitch <= 0) {
    return out;
  }
  const Probe probe(rules, grid, *clearance);
  if (!probe.broken(probe.wire(1, -probe.endless, probe.endless), probe.wire(2, -2 * probe.endless, 2 * probe.endless)).empty()) {
    return out;  // the tracks are too near for plain wires, which Track_rules::broken says: no pad can do better
  }
  const int64_t shortest = std::max<int64_t>(grid.shortest, grid.width);
  // Pads that stick out on one side, in both directions along the wires: the edge that faces the other metal is the high one.
  struct Pad {
    int64_t beside = 0;            // how far it sticks out toward the next track
    int64_t length = 0, past = 0;  // along the wires, and from the via to the edge
    auto operator<=>(const Pad&) const = default;
  };
  std::vector<Pad> kinds;
  for (const auto& pad : pads) {
    const auto [across_lo, across_hi, along_lo, along_hi]
        = grid.horiz ? std::array{pad.yl, pad.yh, pad.xl, pad.xh} : std::array{pad.xl, pad.xh, pad.yl, pad.yh};
    for (const double side : {-across_lo, across_hi}) {
      for (const double past : {-along_lo, along_hi}) {
        const Pad kind{std::llround(side - grid.width / 2.), std::llround(along_hi - along_lo), std::llround(past)};
        if (kind.beside > 0 && std::ranges::find(kinds, kind) == kinds.end()) {
          kinds.push_back(kind);
        }
      }
    }
  }
  // Rectangles of one track: a pad whose edge is at `edge`, which sticks out toward higher (side 1) or lower tracks, and its wire.
  const auto with_wire = [&](const Pad& pad, int track, int side, int64_t edge, int toward, bool long_wire) {
    const int64_t via = edge - toward * pad.past, far = edge - toward * pad.length;
    std::array<ph::Shape, 2> shapes{
        probe.wire(track, std::min(edge, far), std::max(edge, far)),
        probe.wire(track, via - (toward > 0 || long_wire ? probe.endless : ext), via + (toward < 0 || long_wire ? probe.endless : ext))};
    auto& r = shapes[0].rect;
    (side > 0 ? (grid.horiz ? r.yh : r.xh) : (grid.horiz ? r.yl : r.xl)) += side * double(pad.beside);
    return shapes;
  };
  const auto line = [&](int track, int64_t lo, int64_t hi) {
    const auto wire = probe.wire(track, lo, hi);
    return std::array{wire, wire};
  };
  const auto widen = [](int& value, int64_t need) { value = std::max(value, int(std::min<int64_t>(need, never_beside))); };
  for (const auto& pad : kinds) {
    if (grid.pitch - grid.width - pad.beside >= lateral) {
      continue;  // no rule looks from the pad to the next track
    }
    for (int track = 1; track <= grid.masks; ++track) {
      for (const int side : {1, -1}) {
        if (side < 0 && grid.masks <= 1) {
          continue;  // the mirror image
        }
        for (const bool long_wire : {true, false}) {
          if (!long_wire && ext > pad.past) {
            continue;  // the wire goes on past the pad: its own end is another matter
          }
          const auto own = with_wire(pad, track, side, 0, 1, long_wire);
          for (const int64_t length : {probe.endless, shortest}) {
            widen(out.line_end.apart, probe.smallest(out.line_end.apart, probe.reach,
                                                     [&](int64_t gap) { return probe.broken(own, line(track + side, gap, gap + length)).empty(); }));
          }
          // The whole pad beside a wire, or a part of it. The far end of the wire is out of reach.
          const int64_t last = pad.length + probe.reach;
          const auto past = probe.smallest(out.line_end.overlap, last,
                                           [&](int64_t beside) { return probe.broken(own, line(track + side, -beside, probe.endless)).empty(); });
          widen(out.line_end.overlap, past > last ? never_beside : past);
          for (const auto& other : kinds) {
            const auto facing = [&](int64_t gap) { return probe.broken(own, with_wire(other, track + side, -side, gap, -1, true)).empty(); };
            widen(out.pad.apart, probe.smallest(out.pad.apart, probe.reach, facing));
            // Beside each other up to where the other two edges are nearer.
            const int64_t level = std::min(pad.length, other.length);
            const auto beside = probe.smallest(std::min<int64_t>(out.pad.overlap, level), level, [&](int64_t overlap) { return facing(-overlap); });
            widen(out.pad.overlap, beside > level ? never_beside : beside);
          }
        }
      }
    }
  }
  // The router keeps the ordinary spacing between two pads, and between a pad and a wire, without these distances.
  const auto ordinary = [&](const Pad_gap& gap, int64_t beside) {
    const double across = double(std::max<int64_t>(0, grid.pitch - grid.width - beside)), spacing = grid.spacing;
    return across < spacing && gap.apart < std::sqrt(spacing * spacing - across * across) + double(probe.step());
  };
  int64_t most = 0;
  for (const auto& pad : kinds) {
    most = std::max(most, pad.beside);
  }
  if (ordinary(out.line_end, most)) {
    out.line_end = {};
  }
  if (ordinary(out.pad, 2 * most)) {
    out.pad = {};
  }
  for (const auto& pad : kinds) {
    for (int track = 2; out.broken.empty() && track <= kFarthestTrack && int64_t(track) * grid.pitch - grid.width - pad.beside < lateral; ++track) {
      const auto own = with_wire(pad, 1, 1, 0, 1, true);
      for (int64_t offset = -pad.length - probe.reach; offset <= probe.reach; offset += probe.step()) {
        if (auto rule = probe.broken(own, line(1 + track, offset, offset + probe.endless)); !rule.empty()) {
          out.broken.push_back(rule + " between a via pad and a wire " + std::to_string(track) + " tracks apart");
          break;
        }
      }
    }
  }
  // Both pads can protrude into the gap, even when neither reaches the wire on the other track.
  for (const auto& pad : kinds) {
    for (int track = 2; out.broken.empty() && track <= kFarthestTrack && int64_t(track) * grid.pitch - grid.width - pad.beside - most < lateral; ++track) {
      const auto own = with_wire(pad, 1, 1, 0, 1, true);
      for (const auto& other : kinds) {
        if (int64_t(track) * grid.pitch - grid.width - pad.beside - other.beside >= lateral) {
          continue;
        }
        for (int64_t gap = probe.reach; gap >= -std::min(pad.length, other.length); gap -= probe.step()) {
          if (auto rule = probe.broken(own, with_wire(other, 1 + track, -1, gap, -1, true)); !rule.empty()) {
            out.broken.push_back(rule + " between via pads " + std::to_string(track) + " tracks apart");
            return out;
          }
        }
      }
    }
  }
  return out;
}
}  // namespace livehd::routing
