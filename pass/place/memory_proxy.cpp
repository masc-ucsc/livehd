// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "memory_proxy.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <set>
#include <span>
#include <stdexcept>

#include "hash_util.hpp"
#include "node_util.hpp"
#include "pass/liberty/liberty_dff.hpp"
#include "pass/route/route_tech.hpp"
#include "routing_tracks.hpp"

namespace livehd::placement {
namespace {
enum class Proxy_edge { Left, Bottom, Right, Top };

bool vertical_access(Proxy_edge edge) { return edge == Proxy_edge::Bottom || edge == Proxy_edge::Top; }
}  // namespace

bool state_proxy_input(const hhds::Node_class& node, hhds::Port_id pid) {
  const auto op = graph_util::type_op_of(node);
  if (op == Ntype_op::Flop) {
    return pid == Ntype::get_sink_pid(op, "din") || pid == Ntype::get_sink_pid(op, "clock_pin") || pid == Ntype::get_sink_pid(op, "enable");
  }
  const auto off = pid % Ntype::Memory_port_stride;
  return off == 0 || off == 2 || off == 3 || off == 4 || off == 12 || off == 13 || off == 14;
}
std::string memory_pin(hhds::Port_id pid, int bit, bool output) { return std::format("{}{}[{}]", output ? "out_" : "in_", pid, bit); }
Memory_proxy_shape memory_proxy_shape(const hhds::Node_class& node, double flop_area) {
  namespace gu = graph_util;
  uint64_t bits = 0, depth = 0;
  std::set<unsigned> ports;
  for (auto sink : node.inp_sorted_pins()) {
    const auto off = sink.get_port_id() % Ntype::Memory_port_stride;
    if (off == 0) {
      ports.insert(sink.get_port_id() / Ntype::Memory_port_stride);
    }
    if (off == 1 || off == 9) {
      const auto driver = sink.get_driver_pin();
      if (!driver.is_const() || !gu::const_of(driver).is_just_i64() || gu::const_of(driver).to_just_i64() <= 0) {
        throw std::runtime_error("memory proxy needs positive constant width and depth");
      }
      (off == 1 ? bits : depth) = gu::const_of(driver).to_just_i64();
    }
  }
  if (!bits || !depth || ports.empty()) {
    throw std::runtime_error("memory proxy needs width, depth and address ports");
  }
  // Port logic grows with port count. Compounding the area for every
  // elaborated access overflows even for a small array with many readers.
  const auto regular_ports = std::min<size_t>(3, ports.size());
  const double port_factor = std::pow(1.1, regular_ports) * (1.0 + 0.1 * (ports.size() - regular_ports));
  return {bits, depth, double(bits) * double(depth) * flop_area * port_factor};
}
std::map<uint64_t, std::string> memory_proxies(hhds::Graph& graph, physical::Technology& tech, const std::string& liberty, std::string_view route_layers) {
  namespace gu = graph_util;
  std::map<uint64_t, std::string> result;
  double flop_area = std::numeric_limits<double>::infinity();
  std::vector<std::string> signal_layers;  // the metals the router reaches the proxy pins on, filled at the first proxy
  for (auto node : graph.body().nodes()) {
    const auto op = gu::type_op_of(node);
    const bool memory = op == Ntype_op::Memory;
    // For a power-on value the PDK cannot implement, keep the flop itself
    // in the logic graph. Geometry estimates its physical footprint like
    // a native memory; the estimate supplies no initialization or timing arcs.
    if (!memory) {
      if (op != Ntype_op::Flop || !gu::get_driver_of_sink_name(node, "reset_pin").is_invalid()) {
        continue;
      }
      const auto init = gu::get_driver_of_sink_name(node, "initial");
      if (init.is_invalid() || !init.is_const()) {
        continue;
      }
    }
    if (!std::isfinite(flop_area)) {
      flop_area = liberty::smallest_flop_area(liberty).value_or(std::numeric_limits<double>::infinity());
      if (!std::isfinite(flop_area)) {
        throw std::runtime_error("state proxy needs a positive-area flop in synth.liberty");
      }
      // Pins go on signal routing metals only (route.layers, else the technology profile's): a LEF can list metals
      // signals never use first (GT2N's backside stack), and a pin there is out of the router's reach.
      signal_layers = routing::signal_routing_layers(tech, route_layers);
      if (signal_layers.empty()) {
        throw std::runtime_error("memory proxy needs a routing layer");
      }
    }
    const auto flop_bits = memory ? 0 : static_cast<uint64_t>(std::max(1, gu::bits_of(node.create_driver_pin(0))));
    const auto [bits, depth, area] = memory ? memory_proxy_shape(node, flop_area) : Memory_proxy_shape{flop_bits, 1, flop_bits * flop_area};
    physical::Macro macro;
    macro.klass = "BLOCK";
    macro.virtual_proxy = true;
    std::vector<std::string> address, data, control;
    for (auto sink : node.inp_sorted_pins()) {
      if (!state_proxy_input(node, sink.get_port_id())) {
        continue;
      }
      const auto width = std::max(1, gu::bits_of(sink.get_driver_pin()));
      const auto off = sink.get_port_id() % Ntype::Memory_port_stride;
      const bool data_pin = memory ? off == 3 : sink.get_port_id() == Ntype::get_sink_pid(op, "din");
      auto& edge = memory && off == 0 ? address : data_pin ? data : control;
      for (int bit = 0; bit < width; ++bit) {
        auto name = memory_pin(sink.get_port_id(), bit, false);
        macro.pins[name].direction = "INPUT";
        edge.push_back(std::move(name));
      }
    }
    for (auto output : node.out_sorted_pins()) {
      for (int bit = 0; bit < std::max(1, gu::bits_of(output)); ++bit) {
        auto name = memory_pin(output.get_port_id(), bit, true);
        macro.pins[name].direction = "OUTPUT";
        data.push_back(std::move(name));
      }
    }
    const auto layers = [&](bool vertical_edge) {
      // Route away from the edge on the layer's preferred direction. Putting
      // every edge on the first layer can leave only off-grid planar access.
      const auto preferred = vertical_edge ? "VERTICAL" : "HORIZONTAL";
      std::vector<std::string> stack;
      for (const auto& layer_name : signal_layers) {
        if (tech.layers.at(layer_name).direction == preferred) {
          stack.push_back(layer_name);
        }
      }
      if (stack.empty()) {
        stack.push_back(signal_layers.front());
      }
      return stack;
    };
    const auto horizontal_layers = layers(false);
    const auto vertical_layers = layers(true);
    constexpr double track_share = 0.8;
    const auto edge_length = [&](const auto& stack, bool vertical_edge, size_t count) {
      double tracks_per_um = 0;
      for (const auto& name : stack) {
        const auto& layer = tech.layers.at(name);
        const auto pitch = vertical_edge ? layer.pitch_x : layer.pitch_y;
        if (pitch <= 0) {
          return 0.0;  // This layer has no track constraint.
        }
        tracks_per_um += 1 / pitch;
      }
      // Each layer rounds its track capacity down independently.
      return (count + stack.size()) / (track_share * tracks_per_um);
    };
    const double side_um = std::max({std::sqrt(area), edge_length(horizontal_layers, false, address.size()),
                                     edge_length(horizontal_layers, false, control.size()),
                                     edge_length(vertical_layers, true, (data.size() + 1) / 2)});
    const double raw_side = std::ceil(side_um * tech.dbu);
    if (!std::isfinite(raw_side) || raw_side > std::numeric_limits<int>::max() / 8.0) {
      throw std::runtime_error("memory proxy dimensions exceed physical coordinate range");
    }
    macro.width = macro.height = raw_side / tech.dbu;
    const auto capacity = [&](const physical::Layer& layer, bool vertical_edge, size_t count) {
      const double pitch = vertical_edge ? layer.pitch_x : layer.pitch_y;
      return pitch > 0 ? std::max<size_t>(1, static_cast<size_t>(track_share * macro.width / pitch)) : count;
    };
    const auto pins = [&](std::span<const std::string> names, Proxy_edge edge) {
      const auto& stack = vertical_access(edge) ? vertical_layers : horizontal_layers;
      // The proxy is sized from bit area, so a wide memory can have more pins than one layer has tracks along
      // its edge (a 30x8 memory with 241 control pins on a 73 um edge). Fill each layer of the preferred
      // direction up to 80% of its tracks, then the next layer; the last layer takes whatever is left (the
      // track alignment then reports a real shortage instead of an arbitrary one).
      size_t at = 0;
      for (size_t l = 0; l < stack.size() && at < names.size(); ++l) {
        const auto& layer = tech.layers.at(stack[l]);
        const size_t cap = capacity(layer, vertical_access(edge), names.size());
        const size_t take = l + 1 == stack.size() ? names.size() - at : std::min(cap, names.size() - at);
        const double half = std::min(macro.width / 100, std::max(1.0 / tech.dbu, layer.width / 2));
        for (size_t i = 0; i < take; ++i) {
          const double pos = macro.width * (i + 1) / (take + 1);
          physical::Rect rect;
          switch (edge) {
            case Proxy_edge::Left  : rect = {0, pos - half, 2 * half, pos + half}; break;
            case Proxy_edge::Bottom: rect = {pos - half, 0, pos + half, 2 * half}; break;
            case Proxy_edge::Right : rect = {macro.width - 2 * half, pos - half, macro.width, pos + half}; break;
            case Proxy_edge::Top   : rect = {pos - half, macro.height - 2 * half, pos + half, macro.height}; break;
          }
          macro.pins.at(names[at + i]).shapes.push_back({stack[l], rect});
        }
        at += take;
      }
    };
    // A shallow multiport array can have more data pins than the bottom
    // edge has tracks. Use the opposite edge before changing its footprint.
    size_t bottom_capacity = 0;
    for (const auto& layer_name : vertical_layers) {
      bottom_capacity += capacity(tech.layers.at(layer_name), true, data.size());
    }
    const auto data_pins = std::span(data);
    const size_t bottom_count = data.size() <= bottom_capacity ? data.size() : (data.size() + 1) / 2;
    pins(address, Proxy_edge::Left);
    pins(data_pins.first(bottom_count), Proxy_edge::Bottom);
    pins(data_pins.subspan(bottom_count), Proxy_edge::Top);
    pins(control, Proxy_edge::Right);
    // The name keys on the proxy's shape and pins, NOT on the instance: the floorplan stage finds repeated hierarchy
    // copies by matching macro masters, and a per-instance hash made every copy of a memory look different.
    std::string signature = std::format("{}x{}:{:.6f}", bits, depth, macro.width);
    for (const auto& [pin_label, pin_spec] : macro.pins) {
      signature += std::format("|{}:{}", pin_label, pin_spec.direction);
    }
    const auto master = std::format("__livehd_{}_{}_{}_{}", memory ? "memory" : "initialized_flop", bits, depth, hash_util::fnv1a64(signature));
    tech.macros.emplace(master, std::move(macro));
    result.emplace(node.get_debug_nid(), master);
  }
  return result;
}

void align_memory_proxy_pins(physical::Technology& tech, const physical::Floorplan& floorplan) {
  for (auto& [name, macro] : tech.macros) {
    if (!macro.virtual_proxy) {
      continue;
    }
    // Each edge uses a preferred escape layer; varying pin coordinates must
    // share one phase so a rigid origin correction can serve every pin.
    std::map<std::pair<std::string, Proxy_edge>, std::vector<physical::Rect*>> edges;
    for (auto& [label, pin] : macro.pins) {
      (void)label;
      for (auto& shape : pin.shapes) {
        const auto& layer = tech.layers.at(shape.layer);
        if (layer.direction == "VERTICAL" && (shape.rect.yl == 0 || shape.rect.yh == macro.height)) {
          const auto edge = shape.rect.yl == 0 ? Proxy_edge::Bottom : Proxy_edge::Top;
          edges[{shape.layer, edge}].push_back(&shape.rect);
        } else if (layer.direction == "HORIZONTAL" && (shape.rect.xl == 0 || shape.rect.xh == macro.width)) {
          const auto edge = shape.rect.xl == 0 ? Proxy_edge::Left : Proxy_edge::Right;
          edges[{shape.layer, edge}].push_back(&shape.rect);
        }
      }
    }
    for (auto& [key, rectangles] : edges) {
      const bool x = vertical_access(key.second);
      const auto& layer = tech.layers.at(key.first);
      auto patterns = imported_tracks(floorplan, key.first, x).patterns;
      // Unlike macro-track legalization, a LEF pitch without OFFSET still
      // supplies a phase-zero lattice here.
      if (const auto lef = lef_track_pattern(tech, layer, x); patterns.empty() && lef.step > 0) {
        patterns.push_back(lef);
      }
      if (patterns.empty()) {
        continue;  // No known lattice; do not invent a technology pitch.
      }
      std::sort(rectangles.begin(), rectangles.end(), [&](const auto* a, const auto* b) { return x ? a->xl < b->xl : a->yl < b->yl; });
      const auto& first = *rectangles.front();
      const double half = (x ? first.xh - first.xl : first.yh - first.yl) * tech.dbu / 2;
      const double length = (x ? macro.width : macro.height) * tech.dbu;
      const int64_t low = std::ceil(half - 1e-7), high = std::floor(length - half + 1e-7);
      std::set<int64_t> candidates;
      const auto add = [&](int64_t point) {
        if (point >= low && point <= high) {
          candidates.insert(point);
        }
      };
      for (const auto& pattern : patterns) {
        const auto start = pattern.start, pitch = pattern.step;
        auto phase = start % pitch;
        if (phase < 0) {
          phase += pitch;
        }
        if (phase > high) {
          continue;
        }
        const auto steps = phase < low ? 1 + (low - phase - 1) / pitch : 0;
        if (steps > (high - phase) / pitch) {
          continue;
        }
        const auto first_track = phase + steps * pitch;
        // Bound storage by pin count, not macro size. Include enough early
        // tracks to fit every pin, plus neighbors of the desired even spacing.
        // All interleaved patterns participate, including ASAP7's M2 rows.
        auto point = first_track;
        for (size_t i = 0; i < rectangles.size(); ++i) {
          add(point);
          if (pitch > high - point) {
            break;
          }
          point += pitch;
        }
        for (size_t i = 0; i < rectangles.size(); ++i) {
          const auto wanted = std::llround(length * (i + 1) / (rectangles.size() + 1));
          if (wanted < phase) {
            add(phase);
            continue;
          }
          const auto before = phase + (wanted - phase) / pitch * pitch;
          add(before);
          if (pitch <= high - before) {
            add(before + pitch);
          }
        }
      }
      if (candidates.size() < rectangles.size()) {
        throw std::runtime_error(
            std::format("memory proxy edge has too few routing tracks for its pins: {} ({} pins, {} usable tracks on layer {}, "
                        "edge {}, macro {:.2f} um)",
                        name, rectangles.size(), candidates.size(), key.first, static_cast<int>(key.second), macro.width));
      }
      const std::vector<int64_t> positions(candidates.begin(), candidates.end());
      size_t next = 0;
      for (size_t i = 0; i < rectangles.size(); ++i) {
        auto& rect = *rectangles[i];
        const double wanted = length * (i + 1) / (rectangles.size() + 1);
        const auto last = positions.size() - (rectangles.size() - i);
        auto chosen = static_cast<size_t>(std::lower_bound(positions.begin(), positions.end(), wanted) - positions.begin());
        chosen = std::clamp(chosen, next, last);
        if (chosen > next && std::abs(positions[chosen - 1] - wanted) < std::abs(positions[chosen] - wanted)) {
          --chosen;
        }
        next = chosen + 1;
        const double center = double(positions[chosen]) / tech.dbu;
        const double radius = half / tech.dbu;
        if (x) {
          rect.xl = center - radius;
          rect.xh = center + radius;
        } else {
          rect.yl = center - radius;
          rect.yh = center + radius;
        }
      }
    }
  }
}
}  // namespace livehd::placement
