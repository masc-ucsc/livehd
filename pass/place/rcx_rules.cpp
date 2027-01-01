// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "rcx_rules.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <set>
#include <sstream>
#include <stdexcept>

#include "rcx.hpp"
#include "rcx_ordered.hpp"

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
      // DIST capacitances are pF/um. A DIAGUNDER row is half of what two parallel wires with nothing around them share. That
      // half is what the pair adds to a wire: the other half replaces field that the ground rows, made without the
      // partner, counted already.
      rows.push_back({gap, 1000 * (kind == "DIAGUNDER" ? cg : cc), 1000 * cg});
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
// The wires on one line, by their low end.
struct Track {
  struct Entry {
    int64_t reach, lo;  // the highest end up to this wire, which finds the first one that gets to a place
    const Metal* wire;
  };
  std::vector<Entry> wires;
};
// The wires of one layer and direction. Those of the supply are apart: they are far wider, and the width sets how far to search.
struct Plane {
  const Rules::Layer* layer = nullptr;
  bool supply = false;
  std::map<int64_t, Track> lines;
  double half_width = 0;
};
// A parallel wire beside the victim, or on a layer above or below it.
enum Face { left, right, above, below, faces };
struct Exposure {
  const Metal* wire;
  Face face;
  int metal;
  double gap;
  const Rules::Table* pairs;  // for a wire of another layer: what the two share, by the gap
};
// Where an exposure or a wire of another layer over the victim starts or ends. Starts come first: one wire of a layer takes
// over from the last one.
struct Event {
  double x;
  bool end;
  int layer;  // 0 for an exposure
  size_t exposure;
  auto operator<=>(const Event&) const = default;
};

// Half the space between the wires of a layer at its routing pitch.
double beside(const Rules::Layer& layer, double dbu) { return std::max(layer.substrate.front().gap, layer.pitch - layer.width) * dbu / 2; }
// Metal much wider than a wire of another layer is a layer above or below it from where the middle of the wire is under it.
bool covers(const Span& wide, const Span& wire, double beside) {
  return std::abs(wide.cross - wire.cross) <= wide.width / 2 && wide.width > 2 * (wire.width + beside);
}

// A uniform charge over [lo,hi] is equivalent at the span endpoints to
// its total charge at the midpoint. Both ends see the same mutual C.
// The supply does not switch: what a signal shares with it is ground.
void distribute(Snapshot& out, const Metal& a, const Metal* b, double x, double ff) {
  if (!(ff > 0) || (b && a.net == b->net)) {
    return;
  }
  const auto at = [x](const Span& s) { return std::clamp((x - s.lo) / (s.hi - s.lo), 0., 1.); };
  const double u = at(a.span);
  if (!b || b->net == Metal::supply) {
    auto& nodes = out.nets[a.net].tree.nodes;
    nodes[a.span.from].capacitance_ff += ff * (1 - u);
    nodes[a.span.to].capacitance_ff += ff * u;
    return;
  }
  out.add({
      {uint32_t(a.net), uint32_t(b->net)},
      {    a.span.from,     b->span.from},
      {      a.span.to,       b->span.to},
      {              u,      at(b->span)},
      ff
  });
}

struct Sweep {
  std::vector<Exposure> exposures;
  std::vector<Event> events;
  std::vector<std::pair<double, double>> moments;
  std::vector<int> over;  // by layer, how many wires of it are over or under the place that the sweep is at
  // A coupling can charge a net outside this range. Commit both ends
  // together once all workers have finished reading the metal.
  struct Charge {
    const Metal* wire;
    const Metal* other;
    double x, ff;
  };
  std::vector<Charge> charges;
  std::vector<std::pair<const Metal*, size_t>> neighbours;
  const Metal* loop = nullptr;

  void context(const Metal& b) {
    if (loop && b.net != Metal::supply && b.net != loop->net) {
      neighbours.emplace_back(loop, b.net);
    }
  }

  void add(double lo, double hi, Exposure e) {
    if (hi > lo) {
      events.push_back({lo, false, 0, exposures.size()});
      events.push_back({hi, true, 0, exposures.size()});
      exposures.push_back(e);
    }
  }
  void add(double lo, double hi, int layer) {
    if (hi > lo) {
      events.push_back({lo, false, layer, 0});
      events.push_back({hi, true, layer, 0});
    }
  }

  // Track index limits searches to the model's physical reach. Splitting
  // at the projected edges lets an intervening conductor shield only the
  // length it actually covers, even if it belongs to the victim net.
  void candidates(const Metal& a, const Rules::Layer& layer, const Plane& plane, bool parallel, double dbu) {
    const auto& s = a.span;
    const int other = plane.layer->metal;
    const bool same = other == layer.metal;
    if (same && !parallel) {
      return;
    }
    // The tables with metal above or below were made under a whole grid at the routing pitch, and are for all of its
    // area. One wire of it stands for its width and half a space on both sides. The own net counts too: a wire ends
    // there, and no table has the field at an end.
    const double around = beside(*plane.layer, dbu);
    // The wires of a line that get to [start, end].
    const auto visit = [](const Track& track, int64_t start, int64_t end, const auto& use) {
      for (auto p = std::ranges::lower_bound(track.wires, start, {}, &Track::Entry::reach); p != track.wires.end() && p->lo <= end; ++p) {
        if (p->wire->span.hi >= start) {
          use(*p->wire);
        }
      }
    };
    if (!parallel) {
      const auto reach = plane.half_width + around;
      for (auto it = plane.lines.lower_bound(int64_t(std::ceil(s.lo - reach))); it != plane.lines.end() && it->first <= s.hi + reach; ++it) {
        visit(it->second, s.cross, s.cross, [&](const Metal& wire) {
          const double half = wire.span.width / 2 + around;
          context(wire);
          add(std::max<double>(s.lo, it->first - half), std::min<double>(s.hi, it->first + half), other);
        });
      }
      return;
    }
    const Rules::Table* pairs = same ? &layer.substrate : nullptr;  // by distance
    // Of two signals on different layers the lower one finds what they share. The supply is no victim, so a signal looks for
    // it below as well.
    if (other > layer.metal || (plane.supply && !same)) {
      const auto& table = (other > layer.metal ? layer : *plane.layer).diagonal;
      if (const auto it = table.find(std::max(other, layer.metal)); it != table.end() && it->second.front().mutual > 0) {
        pairs = &it->second;
      }
    }
    if (!pairs && plane.half_width < s.width / 2 + around) {
      return;  // nothing here is wide enough to cover the wire
    }
    // From the wire outwards on each side. Behind a line that covers the whole wire, only what is closer than its wires counts.
    const auto outwards = [&](auto it, auto end) {
      const double middles = plane.half_width + s.width / 2;
      double reach = middles + (pairs ? pairs->back().gap * dbu : 0);
      for (; it != end && std::abs(it->first - s.cross) <= reach; ++it) {
        const auto cross = it->first;
        const auto face = !same ? (other > layer.metal ? above : below) : cross < s.cross ? left : right;
        auto covered = s.lo;
        double farthest = 0;
        visit(it->second, s.lo, s.hi, [&](const Metal& wire) {
          const auto& t = wire.span;
          const double gap = std::abs(cross - s.cross) - (s.width + t.width) / 2;
          if (!same && covers(t, s, around)) {
            context(wire);
            add(std::max(s.lo, t.lo), std::min(s.hi, t.hi), other);
          } else if (pairs && !(same && cross == s.cross) && gap / dbu <= pairs->back().gap) {
            context(wire);
            add(std::max(s.lo, t.lo), std::min(s.hi, t.hi), Exposure{&wire, face, other, std::max(0., gap / dbu), pairs});
            covered = t.lo <= covered ? std::max(covered, t.hi) : covered;
            farthest = std::max(farthest, gap);
          }
        });
        if (covered >= s.hi) {
          reach = std::min(reach, middles + farthest);
        }
      }
    };
    const auto middle = plane.lines.lower_bound(s.cross);
    outwards(middle, plane.lines.end());
    outwards(std::make_reverse_iterator(middle), plane.lines.rend());
  }

  void charge(const Metal& a, const Rules::Layer& layer, double dbu) {
    const auto& s = a.span;
    std::ranges::sort(events);
    std::array<std::set<std::tuple<int, double, size_t>>, faces> active;
    // Integrate partial overlaps before emitting. Orthogonal crossings
    // can split a long parallel run into thousands of short intervals.
    moments.assign(exposures.size(), {});
    const auto accumulate = [&](const Exposure& e, double x, double ff) {
      auto& [charge, moment] = moments[&e - exposures.data()];
      charge += ff;
      moment += x * ff;
    };
    auto nearest = [&](Face f) -> const Exposure* { return active[f].empty() ? nullptr : &exposures[std::get<2>(*active[f].begin())]; };
    // The nearest layers with metal below and above, 0 for none, and the table made under such layers.
    int bot = 0, top = 0;
    const auto* table = &layer.substrate;
    double last = s.lo;
    const auto interval = [&](double end) {
      if (last >= end) {
        return;
      }
      const auto x = (last + end) / 2;
      const auto length = (end - last) / dbu;
      last = end;
      double ground = 0;
      for (auto side : {left, right}) {
        const auto* peer = nearest(side);
        if (!peer) {
          ground += table->back().ground;
        } else {
          const auto row = Rules::sample(*table, peer->gap);
          ground += row.ground;
          // Each side supplies half the shared value so an asymmetric
          // vertical context cannot make the capacitance matrix asymmetric.
          // The supply is no victim: nothing gives the other half.
          accumulate(*peer, x, length * row.mutual * (peer->wire->net == Metal::supply ? 1 : .5));
        }
      }
      // Extra width adds area but no side walls. The ground part that is left beside the closest neighbor is
      // mostly area: one side of it is about what a nominal width adds. Some tables have the side walls there too,
      // and more of it than for a wire alone.
      const double extra = s.width / (dbu * layer.width) - 1;
      const double area = std::min(table->front().ground, table->back().ground);
      charges.push_back({&a, nullptr, x, length * (ground + extra * area)});
      for (auto side : {above, below}) {
        const auto* diag = nearest(side);
        if (!diag || (side == above ? top && top < diag->metal : bot > diag->metal)) {
          continue;  // nothing there, or metal between the two
        }
        const auto row = Rules::sample(*diag->pairs, diag->gap);
        // The table knows no other metal. Close neighbors on the own layer screen this pair as they screen the ground.
        const double isolated = 2 * table->back().ground;
        const double open = isolated > 0 ? std::min(1., ground / isolated) : 1;
        // Equal-distance neighbors must be invariant under reflection
        // and DEF ordering. Split the calibrated pair budget between them.
        const auto& candidates = active[side];
        const auto last_tie = candidates.upper_bound({std::abs(diag->metal - layer.metal), diag->gap, exposures.size()});
        const auto count = std::distance(candidates.begin(), last_tie);
        for (auto it = candidates.begin(); it != last_tie; ++it) {
          accumulate(exposures[std::get<2>(*it)], x, length * open * row.mutual / count);
        }
      }
    };
    for (const auto& e : events) {
      if (e.layer) {
        over[e.layer] += e.end ? -1 : 1;
        // The nearest layer on that side with metal here. Only a change of it changes the table.
        const int step = e.layer < layer.metal ? -1 : 1, none = step < 0 ? 0 : int(over.size());
        int near = layer.metal + step;
        while (near != none && !over[near]) {
          near += step;
        }
        near = near == none ? 0 : near;
        if (auto& now = step < 0 ? bot : top; near != now) {
          interval(e.x);
          now = near;
          const auto ctx = layer.contexts.find({bot, top});
          table = ctx == layer.contexts.end() ? &layer.substrate : &ctx->second;
        }
        continue;
      }
      interval(e.x);
      const auto& c = exposures[e.exposure];
      const auto key = std::tuple{std::abs(layer.metal - c.metal), c.gap, e.exposure};
      if (e.end) {
        active[c.face].erase(key);
      } else {
        active[c.face].insert(key);
      }
    }
    interval(s.hi);
    for (size_t i = 0; i < moments.size(); ++i) {
      const auto [ff, moment] = moments[i];
      if (ff > 0) {
        charges.push_back({&a, exposures[i].wire, moment / ff, ff});
      }
    }
    events.clear();
    exposures.clear();
  }
};
}  // namespace

void extract_metal(Snapshot& out, const Rules& rules, std::vector<Metal>& metal, int64_t dbu, unsigned threads) {
  metal.shrink_to_fit();  // the couplings need the room
  std::map<std::tuple<int, bool, bool>, Plane> planes;
  for (const auto& wire : metal) {
    const auto& s = wire.span;
    const auto& layer = rules.layers.at(s.layer);
    auto& plane = planes[{layer.metal, s.horizontal, wire.net == Metal::supply}];
    plane.layer = &layer;
    plane.supply = wire.net == Metal::supply;
    plane.half_width = std::max(plane.half_width, s.width / 2);
    auto& track = plane.lines[s.cross];
    track.wires.push_back({s.hi, s.lo, &wire});
  }
  for (auto& [key, plane] : planes) {
    for (auto& [cross, track] : plane.lines) {
      track.wires.shrink_to_fit();
      std::ranges::sort(track.wires, {}, &Track::Entry::lo);
      for (size_t i = 1; i < track.wires.size(); ++i) {
        track.wires[i].reach = std::max(track.wires[i].reach, track.wires[i - 1].reach);
      }
    }
  }
  const size_t levels = planes.empty() ? 0 : std::get<0>(planes.rbegin()->first) + 1;
  const bool loops = std::ranges::any_of(out.nets, [](const auto& net) { return !net.parallel.empty(); });
  const auto scan = [&](Sweep& sweep, size_t i) {
    const auto& wire = metal[i];
    if (wire.net == Metal::supply) {
      return;
    }
    const auto& layer = rules.layers.at(wire.span.layer);
    sweep.over.resize(levels);
    const auto collect = [&](const Metal* loop) {
      sweep.loop = loop;
      for (const auto& [key, plane] : planes) {
        sweep.candidates(wire, layer, plane, std::get<1>(key) == wire.span.horizontal, dbu);
      }
    };
    collect(out.nets[wire.net].parallel.empty() ? nullptr : &wire);
    const size_t start = sweep.charges.size();
    sweep.charge(wire, layer, dbu);
    // A crossing can screen a coupling from the other side of a loop.
    // That wire need never cross the loop itself. Retain the context of
    // the span computing the pair for both ends of the receiving span.
    // Revisit only spans that actually put charge on a loop.
    if (loops) {
      for (size_t j = start; j < sweep.charges.size(); ++j) {
        const auto* peer = sweep.charges[j].other;
        if (peer && peer->net != Metal::supply && peer->net != wire.net && !out.nets[peer->net].parallel.empty()) {
          collect(peer);
          sweep.events.clear();
          sweep.exposures.clear();
        }
      }
    }
  };
  const auto publish = [&](Sweep& sweep) {
    for (const auto& [wire, neighbour] : sweep.neighbours) {
      out.loop_context[{wire->net, wire->span.from}].insert(neighbour);
      out.loop_context[{wire->net, wire->span.to}].insert(neighbour);
    }
    for (const auto& c : sweep.charges) {
      distribute(out, *c.wire, c.other, c.x, c.ff);
    }
    sweep.charges.clear();
    sweep.neighbours.clear();
  };
  detail::ordered_ranges<Sweep>(metal.size(), threads, 512, scan, publish);
}
}  // namespace livehd::rcx
