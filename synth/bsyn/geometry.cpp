// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "geometry.hpp"

#include <format>
#include <stdexcept>

namespace livehd::bsyn {
namespace fast = timing::fast;
unsigned Geometry::Axis::bin(double p) const { return static_cast<unsigned>(std::clamp((p - origin) / step, 0., 15.)); }
// An interval stretches in proportion to the added master area between
// its ends. Smooth empty strips with one average strip as the denominator.
double Geometry::Axis::map(double p) const {
  const auto k = bin(p);
  double sum = 0;
  for (auto a : seed) {
    sum += a;
  }
  double shift = 0;
  for (unsigned i = 0; i <= k; ++i) {
    const double mass = std::max(seed[i], sum / seed.size());
    if (mass > 0) {
      shift += std::clamp(p - origin - i * step, 0., step) * (trial[i] - seed[i]) / mass;
    }
  }
  return p + shift;
}

double Geometry::distance(Point a, Point b) const {
  return std::abs(x.map(a.x) - x.map(b.x)) / layout.fit.pitch_x + std::abs(y.map(a.y) - y.map(b.y)) / layout.fit.pitch_y;
}

Path_wire Geometry::path(uint32_t driver, std::span<const uint32_t> sinks, size_t count) const {
  if (!pins.at(driver).known) {
    return {};
  }
  Path_wire result{layout.fit, -1, count};
  for (auto p : sinks) {
    if (pins.at(p).known) {
      result.distance = std::max(result.distance, distance(pins[driver], pins[p]));
    }
  }
  return result;
}

size_t Geometry::apply(const fast::Bound_graph& bound, fast::Wire_model& wires, bool control) {
  const auto& nl = *bound.netlist;
  const auto& types = nl.types();
  const auto corners = types.corners();
  const auto none = fast::no_index;
  std::vector<std::string> names(nl.cells());
  for (auto& port : nl.ports()) {
    names[port.cell] = port.name;
  }
  pins.assign(nl.pins(), {});
  std::vector<Point> centers(nl.cells());
  std::vector<uint32_t> unknown;
  size_t anchors = 0;
  for (uint32_t c = 0; c < nl.cells(); ++c) {
    const bool cell = bound.cell_node[c].is_valid();
    if (cell) {
      names[c] = bound.name(c);
    }
    const auto& name = names[c];
    const auto& type = types.type(nl.type_of(c));
    const auto master = layout.masters.find(name);
    if (cell && (master == layout.masters.end() || master->second != type.name)) {
      unknown.push_back(c);
      continue;
    }
    unsigned count = 0;
    auto& center = centers[c];
    for (auto p = nl.first_pin(c); p < nl.first_pin(c + 1); ++p) {
      auto label = cell ? std::format("{}:{}", name, nl.pin_type(p).name) : name;
      auto pos = layout.pins.find(label);
      if (pos == layout.pins.end()) {
        continue;
      }
      auto [px, py] = pos->second;
      pins[p] = {px, py, true};
      center.x += px;
      center.y += py;
      ++count;
    }
    if (count) {
      center = {center.x / count, center.y / count, true};
      anchors += cell;
    } else {
      unknown.push_back(c);
    }
  }
  if (!initialized) {
    if (!anchors) {
      throw std::runtime_error("no matching placed cell pins for backward timing");
    }
    Point low{1e100, 1e100}, high{-1e100, -1e100};
    for (auto p : pins) {
      if (!p.known) {
        continue;
      }
      low.x = std::min(low.x, p.x);
      low.y = std::min(low.y, p.y);
      high.x = std::max(high.x, p.x);
      high.y = std::max(high.y, p.y);
    }
    x.origin = low.x;
    y.origin = low.y;
    x.step = std::max((high.x - low.x) / 16, 1e-6);
    y.step = std::max((high.y - low.y) / 16, 1e-6);
  }
  // New cells start at their known readers' centroid. Each driving net
  // gets one vote divided among all its sinks (including external loads).
  const auto position = [&](uint32_t p) { return pins[p].known ? pins[p] : centers[nl.cell_of(p)]; };
  for (unsigned sweep = 0; sweep <= 15 && !unknown.empty(); ++sweep) {
    for (auto c : unknown) {
      double weight = 0, px = 0, py = 0;
      const auto add = [&](uint32_t p, double w) {
        if (p == none) {
          return;
        }
        const auto point = position(p);
        if (!point.known) {
          return;
        }
        weight += w;
        px += w * point.x;
        py += w * point.y;
      };
      for (auto p = nl.first_pin(c); p < nl.first_pin(c + 1); ++p) {
        auto n = nl.net_of(p);
        if (n == none) {
          continue;
        }
        auto sinks = nl.sinks_of(n);
        if (sinks.empty()) {
          continue;
        }
        if (nl.is_driver(p)) {
          for (auto q : sinks) {
            add(q, 1. / sinks.size());
          }
        } else if (sweep) {
          add(nl.driver_of(n), 1. / sinks.size());
        }
      }
      if (weight) {
        centers[c] = {px / weight, py / weight, true};
      }
    }
  }
  if (!control) {
    x.trial = {};
    y.trial = {};
    for (uint32_t c = 0; c < nl.cells(); ++c) {
      auto center = centers[c];
      const auto& type = types.type(nl.type_of(c));
      if (!center.known || type.memory || bound.cell_node[c].is_invalid()) {
        continue;
      }
      x.trial[x.bin(center.x)] += type.area;
      y.trial[y.bin(center.y)] += type.area;
    }
    if (!initialized) {
      x.seed = x.trial;
      y.seed = y.trial;
    }
  }
  for (uint32_t p = 0; p < nl.pins(); ++p) {
    pins[p] = position(p);
  }
  wires.net_cap_ff.resize(nl.nets() * corners);
  wires.sink_delay_ps.resize(nl.pins() * corners);
  wires.sink_slew_ps.resize(nl.pins() * corners);
  for (uint32_t n = 0; n < nl.nets(); ++n) {
    auto d = nl.driver_of(n);
    auto sinks = nl.sinks_of(n);
    if (d == none || !pins[d].known || sinks.empty() || std::ranges::any_of(sinks, [&](auto p) { return !pins[p].known; })) {
      continue;
    }
    const auto& fit = layout.fit;
    const auto load = [&](uint32_t p, unsigned k) {
      const auto t = nl.type_of(nl.cell_of(p)), local = nl.local_of(p);
      return std::max(types.pin_cap(t, local, k, 0), types.pin_cap(t, local, k, 1));
    };
    std::vector<double> pin_total(corners, 0.);
    for (auto p : sinks) {
      for (unsigned k = 0; k < corners; ++k) {
        pin_total[k] += load(p, k);
      }
    }
    double total = 0;
    for (auto p : sinks) {
      auto len = fit.length(distance(pins[d], pins[p]));
      total += len;
      if (!wires.sink_res_kohm.empty()) {
        wires.sink_res_kohm[p] = 0;
      }
      for (unsigned k = 0; k < corners; ++k) {
        const double pin = load(p, k);
        wires.sink_delay_ps[p * corners + k] = wires.sink_slew_ps[p * corners + k] = fit.delay(len, sinks.size(), pin, std::max(0., pin_total[k] - pin));
      }
    }
    // Shared routing grows slower than a star. When the same seed driver
    // has measured wire C, add only the model's delta to that measurement.
    double cap = fit.c * total / std::sqrt(sinks.size());
    auto c = nl.cell_of(d);
    if (bound.cell_node[c].is_valid()) {
      const auto& node = bound.cell_node[c];
      auto m = layout.measured_ff.find({std::string(node.get_graph()->get_name()), std::string(node.get_name())});
      if (m != layout.measured_ff.end()) {
        if (!initialized) {
          seed_cap[names[c]] = cap;
        }
        if (auto old = seed_cap.find(names[c]); old != seed_cap.end()) {
          cap = std::max(0., m->second + cap - old->second);
        }
      }
    }
    for (unsigned k = 0; k < corners; ++k) {
      wires.net_cap_ff[n * corners + k] = cap;
    }
  }
  initialized = true;
  return anchors;
}
}  // namespace livehd::bsyn
