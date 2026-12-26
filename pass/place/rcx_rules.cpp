// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "rcx_rules.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <set>
#include <sstream>
#include <stdexcept>

#include "rcx.hpp"

namespace livehd::rcx {
std::string Rules::nominal(const physical::Technology& tech, const placement::Route_technology_rc& rc) {
  std::string out = "Extraction Rules for OpenRCX\nDensityModel 0\n";
  size_t count = 0;
  for (size_t i = 0; i < tech.routing_layers.size(); ++i) {
    const auto& name = tech.routing_layers[i];
    const auto& layer = tech.layers.at(name);
    const auto it = rc.layers.find(name);
    if (it == rc.layers.end()) {
      continue;  // Preserve LEF numbering across uncharacterized layers.
    }
    const auto [r, c] = it->second;
    const double pitch = layer.direction == "VERTICAL" ? layer.pitch_x : layer.pitch_y;
    const double width = layer.width;
    if (!(pitch > width && width > 0 && r > 0 && c > 0 && std::isfinite(pitch + r + c))) {
      continue;
    }
    // Effective C at full occupancy: half ground, half split between
    // adjacent tracks. Each OVER row describes one side, in pF/um.
    const double side = c / 4000;
    out += std::format("Metal {} RESOVER 0\nDIST count 1 width {}\n0 0 0 {}\nEND DIST\n", i + 1, width, r / 1000);
    out += std::format("Metal {} OVER 0\nDIST count 2 width {}\n{} {} {} 0\n{} 0 {} 0\nEND DIST\n", i + 1, width, pitch - width, side, side, 2 * pitch - width,
                       side);
    ++count;
  }
  if (!count) {
    throw std::invalid_argument("need LEF routing layers with pitch, width and positive R and C. Supply missing layer RC with --set synth.wire_rc=setRC.tcl");
  }
  return out + "END DensityModel 0\n";
}

Rules Rules::read(std::istream& in, const physical::Technology& tech, const placement::Route_technology_rc* rc) {
  Rules rules;
  std::string line;
  if (!std::getline(in, line) || !line.starts_with("Extraction Rules for OpenRCX")) {
    throw std::invalid_argument("expected OpenRCX extraction rules");
  }
  int metal = 0, lower = 0, upper = 0;
  std::string kind;
  bool density = false;
  while (std::getline(in, line)) {
    std::istringstream head(line);
    std::string key;
    head >> key;
    if (key == "DensityModel") {
      int corner;
      if (density || !(head >> corner) || corner != 0) {
        throw std::invalid_argument("expected a single DensityModel 0");
      }
      density = true;
    }
    if (key == "Metal") {
      lower = upper = 0;
      if (!(head >> metal >> kind) || metal < 1) {
        throw std::invalid_argument("bad OpenRCX metal header");
      }
      if (kind == "OVER" || kind == "RESOVER") {
        head >> lower;
        std::string under;
        if (head >> under && (under != "UNDER" || !(head >> upper))) {
          throw std::invalid_argument("bad OpenRCX context");
        }
      } else if (kind == "UNDER" || kind == "DIAGUNDER") {
        head >> upper;
      }
    }
    if (key != "DIST") {
      continue;
    }
    int count;
    double width;
    std::string field;
    if (!metal || !(head >> field) || field != "count" || !(head >> count >> field) || field != "width" || !(head >> width) || count < 0 || !(width > 0)
        || !std::isfinite(width)) {
      throw std::invalid_argument("bad OpenRCX DIST header");
    }
    Table rows;
    double resistance = 0;
    for (int i = 0; i < count; ++i) {
      double gap, cc, cg, r;
      if (!std::getline(in, line) || !(std::istringstream(line) >> gap >> cc >> cg >> r) || !std::isfinite(gap + cc + cg + r) || gap < 0 || cc < 0 || cg < 0
          || r < 0) {
        throw std::invalid_argument("invalid OpenRCX calibration row");
      }
      if (kind == "RESOVER") {
        if (!i) {
          resistance = 1000 * r;  // ohm/nm
        } else if (resistance != 1000 * r) {
          throw std::invalid_argument("spacing-dependent RESOVER unsupported");
        }
        continue;
      }
      if (!rows.empty() && gap <= rows.back().gap) {
        throw std::invalid_argument("OpenRCX gaps must increase");
      }
      // DIST capacitances are pF/um. Use the two exposed sides
      // of the isolated DIAGUNDER calibration pair.
      rows.push_back({gap, 1000 * (kind == "DIAGUNDER" ? 2 * cg : cc), 1000 * cg});
    }
    if (!std::getline(in, line) || !line.starts_with("END DIST")) {
      throw std::invalid_argument("missing END DIST in OpenRCX rules");
    }
    if (!count || size_t(metal) > tech.routing_layers.size()) {
      continue;
    }
    const auto& name = tech.routing_layers[metal - 1];
    const auto& lef = tech.layers.at(name);
    if (std::abs(width - lef.width) > 1e-6) {
      continue;  // Use only the nominal LEF width.
    }
    auto& layer = rules.layers[name];
    layer.metal = metal;
    layer.width = width;
    layer.pitch = lef.direction == "VERTICAL" ? lef.pitch_x : lef.pitch_y;
    if (kind == "RESOVER" && lower == 0) {
      layer.resistance = resistance;
    } else if (kind == "DIAGUNDER" && upper > metal) {
      layer.diagonal[upper] = std::move(rows);
    } else if (kind == "OVER" && !lower && !upper) {
      layer.substrate = std::move(rows);
    } else if (kind == "OVER" || kind == "UNDER") {
      layer.contexts[{lower, upper}] = std::move(rows);
    }
  }
  std::erase_if(rules.layers, [](const auto& x) { return x.second.substrate.empty(); });
  if (rules.layers.empty()) {
    throw std::invalid_argument("no nominal-width OVER 0 table matches the LEF routing stack");
  }
  // Keep the same pin metal, signal pair and via characterization that
  // rcpred uses. A partial deck can still characterize individual spans.
  if (rc) {
    auto calibrated = *rc;
    rules.configure(calibrated);
    auto profile = bsyn::derive_wire_profile(tech, calibrated, nullptr);
    if (profile && rules.layers.contains(profile->lower) && rules.layers.contains(profile->upper)) {
      auto& fit = profile->fit;
      // Before placement assume one exposed side and one close neighbor.
      const auto per_um = [&](const std::string& name) {
        const auto& rows = rules.layers.at(name).substrate;
        return rows.back().ground + rows.front().ground + rows.front().mutual;
      };
      fit.c = .5 * (per_um(profile->lower) + per_um(profile->upper)) * fit.pitch_x;
      // Until the actual pin layers are known, split the difference
      // between the original 1.6-stack fit and two full stacks.
      fit.k_via = 1.8;
      fit.k_turn = 1;
      fit.access_tracks = 4;  // one landing and one escape per endpoint
      profile->source = "OpenRCX signal pair";
      rules.signal = std::move(profile);
    }
  }
  return rules;
}

void Rules::calibrate(placement::Wire_rc& wire, double scale) const {
  if (!signal) {
    return;
  }
  const auto& fit = signal->fit;
  if (fit.c > 0 && fit.pitch_x > 0) {
    wire.horizontal_c = wire.vertical_c = fit.c / fit.pitch_x * scale;
  }
  // One path crosses two pin stacks and an estimated sqrt(readers) - 1 changes of direction. Each end gets half.
  wire.access = {.5 * fit.access_tracks * fit.c * scale, fit.via * scale, .5 * fit.k_turn * fit.via * scale};
  wire.source += ", " + signal->source;
}

Rules::Row Rules::sample(const Table& rows, double gap) {
  auto it = std::ranges::lower_bound(rows, gap, {}, &Row::gap);
  if (it == rows.end()) {
    return {gap, 0, rows.back().ground};
  }
  if (it == rows.begin()) {
    return *it;
  }
  const auto& a = *std::prev(it);
  const auto t = (gap - a.gap) / (it->gap - a.gap);
  return {gap, std::lerp(a.mutual, it->mutual, t), std::lerp(a.ground, it->ground, t)};
}

void Rules::configure(placement::Route_technology_rc& model) const {
  for (const auto& [name, layer] : layers) {
    auto& rc = model.layers[name];
    if (layer.resistance > 0) {
      rc.r = layer.resistance;
    }
    rc.c = 2 * layer.substrate.back().ground;
    // The geometry sweep below owns all wire capacitance on calibrated layers.
    model.coupling_ff_um[name] = {0, 0};
  }
}
namespace {
using Span = placement::Route_geometry::Span;
struct Track {
  std::vector<const Metal*> wires;
  int64_t longest = 0;
};
struct Plane {
  const Rules::Layer* layer = nullptr;
  std::map<int64_t, Track> lines;
  double half_width = 0;
};
enum Face { left, right, below, above, diagonal, faces };
struct Exposure {
  const Metal* wire;
  Face face;
  int metal;
  double gap;
};
struct Event {
  double x;
  bool start;
  size_t exposure;
  auto operator<=>(const Event&) const = default;
};

// A uniform charge over [lo,hi] is equivalent at the span endpoints to
// its total charge at the midpoint. Both ends see the same mutual C.
void distribute(Snapshot& out, const Metal& a, const Metal* b, double x, double ff) {
  if (!(ff > 0) || (b && a.net == b->net)) {
    return;
  }
  const auto weights = [x](const Span& s) {
    const auto u = std::clamp((x - s.lo) / (s.hi - s.lo), 0., 1.);
    return std::array{
        std::pair{s.from, 1 - u},
        std::pair{  s.to,     u}
    };
  };
  for (auto [i, wi] : weights(a.span)) {
    if (!b) {
      out.nets[a.net].tree.nodes[i].capacitance_ff += ff * wi;
      continue;
    }
    for (auto [j, wj] : weights(b->span)) {
      const double c = ff * wi * wj;
      if (c > 0) {
        out.nets[a.net].coupling.push_back({i, b->net, j, c});
        out.nets[b->net].coupling.push_back({j, a.net, i, c});
      }
    }
  }
}

struct Sweep {
  std::vector<Exposure> exposures;
  std::vector<Event> events;

  void add(double lo, double hi, Exposure e) {
    if (hi > lo) {
      events.push_back({lo, true, exposures.size()});
      events.push_back({hi, false, exposures.size()});
      exposures.push_back(e);
    }
  }

  // Track index limits searches to the model's physical reach. Splitting
  // at the projected edges lets an intervening conductor shield only the
  // length it actually covers, even if it belongs to the victim net.
  void candidates(const Metal& a, const Rules::Layer& layer, const Plane& plane, bool parallel, double dbu) {
    const auto& s = a.span;
    const int other = plane.layer->metal;
    const bool same = other == layer.metal;
    double reach = plane.half_width;
    if (parallel) {
      const auto* table = &layer.substrate;
      if (!same) {
        const auto it = layer.diagonal.find(other);
        if (it == layer.diagonal.end() || it->second.front().mutual == 0) {
          return;
        }
        table = &it->second;
      }
      reach += s.width / 2 + table->back().gap * dbu;
    } else if (same) {
      return;
    }
    const auto lo = (parallel ? s.cross : s.lo) - reach;
    const auto hi = (parallel ? s.cross : s.hi) + reach;
    for (auto it = plane.lines.lower_bound(int64_t(std::ceil(lo))); it != plane.lines.end() && it->first <= hi; ++it) {
      const auto& [cross, track] = *it;
      if (same && cross == s.cross) {
        continue;
      }
      const auto start = parallel ? s.lo : s.cross;
      const auto end = parallel ? s.hi : s.cross;
      auto p = std::ranges::lower_bound(track.wires, start - track.longest, {}, [](auto w) { return w->span.lo; });
      for (; p != track.wires.end() && (*p)->span.lo <= end; ++p) {
        const auto& t = (*p)->span;
        if (t.hi < start) {
          continue;
        }
        if (parallel) {
          const double gap = std::max(0., (std::abs(cross - s.cross) - (s.width + t.width) / 2) / dbu);
          add(std::max(s.lo, t.lo), std::min(s.hi, t.hi), {*p, same ? (cross < s.cross ? left : right) : diagonal, other, gap});
        } else {
          add(std::max<double>(s.lo, cross - t.width / 2), std::min<double>(s.hi, cross + t.width / 2), {*p, other < layer.metal ? below : above, other, 0});
        }
      }
    }
  }

  void charge(Snapshot& out, const Metal& a, const Rules::Layer& layer, double dbu) {
    const auto& s = a.span;
    std::ranges::sort(events);
    std::array<std::set<std::tuple<int, double, size_t>>, faces> active;
    // Integrate partial overlaps before emitting. Orthogonal crossings
    // can split a long parallel run into thousands of short intervals.
    std::vector<std::pair<double, double>> moments(exposures.size());
    const auto accumulate = [&](const Exposure& e, double x, double ff) {
      auto& [charge, moment] = moments[&e - exposures.data()];
      charge += ff;
      moment += x * ff;
    };
    auto nearest = [&](Face f) -> const Exposure* { return active[f].empty() ? nullptr : &exposures[std::get<2>(*active[f].begin())]; };
    double last = s.lo;
    const auto interval = [&](double end) {
      if (last >= end) {
        return;
      }
      const auto x = (last + end) / 2;
      const auto length = (end - last) / dbu;
      last = end;
      const auto* bot = nearest(below);
      const auto* top = nearest(above);
      const auto ctx = layer.contexts.find({bot ? bot->metal : 0, top ? top->metal : 0});
      const auto& table = ctx == layer.contexts.end() ? layer.substrate : ctx->second;
      double ground = 0;
      for (auto side : {left, right}) {
        const auto* peer = nearest(side);
        if (!peer) {
          ground += table.back().ground;
        } else {
          const auto row = Rules::sample(table, peer->gap);
          ground += row.ground;
          // Each side supplies half the shared value so an asymmetric
          // vertical context cannot make the capacitance matrix asymmetric.
          accumulate(*peer, x, length * row.mutual * .5);
        }
      }
      distribute(out, a, nullptr, x, length * ground * s.width / (dbu * layer.width));
      if (const auto* diag = nearest(diagonal); diag && (!top || top->metal >= diag->metal)) {
        const auto row = Rules::sample(layer.diagonal.at(diag->metal), diag->gap);
        // Equal-distance neighbors must be invariant under reflection
        // and DEF ordering. Split the calibrated pair budget between them.
        const auto& candidates = active[diagonal];
        const auto last_tie = candidates.upper_bound({diag->metal - layer.metal, diag->gap, exposures.size()});
        const auto count = std::distance(candidates.begin(), last_tie);
        for (auto it = candidates.begin(); it != last_tie; ++it) {
          accumulate(exposures[std::get<2>(*it)], x, length * row.mutual / count);
        }
      }
    };
    for (const auto& e : events) {
      interval(e.x);
      const auto& c = exposures[e.exposure];
      const auto key = std::tuple{std::abs(layer.metal - c.metal), c.gap, e.exposure};
      if (e.start) {
        active[c.face].insert(key);
      } else {
        active[c.face].erase(key);
      }
    }
    interval(s.hi);
    for (size_t i = 0; i < moments.size(); ++i) {
      const auto [ff, moment] = moments[i];
      if (ff > 0) {
        distribute(out, a, exposures[i].wire, moment / ff, ff);
      }
    }
    events.clear();
    exposures.clear();
  }
};
}  // namespace

void extract_metal(Snapshot& out, const Rules& rules, std::vector<Metal>& metal, int64_t dbu) {
  std::map<std::pair<int, bool>, Plane> planes;
  for (const auto& wire : metal) {
    const auto& s = wire.span;
    const auto& layer = rules.layers.at(s.layer);
    auto& plane = planes[{layer.metal, s.horizontal}];
    plane.layer = &layer;
    plane.half_width = std::max(plane.half_width, s.width / 2);
    auto& track = plane.lines[s.cross];
    track.wires.push_back(&wire);
    track.longest = std::max(track.longest, s.hi - s.lo);
  }
  for (auto& [key, plane] : planes) {
    for (auto& [cross, track] : plane.lines) {
      std::ranges::sort(track.wires, {}, [](auto w) { return w->span.lo; });
    }
  }
  Sweep sweep;
  for (const auto& wire : metal) {
    const auto& layer = rules.layers.at(wire.span.layer);
    for (const auto& [key, plane] : planes) {
      sweep.candidates(wire, layer, plane, key.second == wire.span.horizontal, dbu);
    }
    sweep.charge(out, wire, layer, dbu);
  }
}
}  // namespace livehd::rcx
