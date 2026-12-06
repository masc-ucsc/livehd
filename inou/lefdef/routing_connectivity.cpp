// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "routing_connectivity.hpp"

#include <algorithm>
#include <cmath>
#include <set>
#include <stdexcept>
#include <unordered_map>

#include "index_union_find.hpp"
#include "routing_geometry.hpp"
#include "routing_occupancy.hpp"

namespace livehd::physical {
Route_components::Route_components(const Floorplan& fp) : frame_(&fp), data_(fp.components.data()), size_(fp.components.size()) {
  cells_.reserve(size_);
  for (const auto& c : fp.components) {
    if (!cells_.emplace(c.name, &c).second) {
      throw std::invalid_argument("duplicate component name");
    }
  }
}
bool Route_components::matches(const Floorplan& fp) const {
  return frame_ == &fp && data_ == fp.components.data() && size_ == fp.components.size();
}
bool Route_components::needs_route(const Technology& tech, const Net& net) const {
  if (net.connections.size() != 1) {
    return net.connections.size() > 1;
  }
  const auto& endpoint = net.connections.front();
  const auto  cell     = find(endpoint.instance);
  if (endpoint.instance == "PIN" || cell == end()) {
    return false;
  }
  // A connection the library cannot resolve has no second port to join.
  const auto master = tech.macros.find(cell->second->macro);
  if (master == tech.macros.end()) {
    return false;
  }
  const auto pin = master->second.pins.find(endpoint.pin);
  return pin != master->second.pins.end() && pin->second.access_count() > 1;
}
namespace {
Route_connectivity check_connectivity(const Technology& tech, const Floorplan& fp, const Net& net,
                                      const Route_components* components, const Route_width_rules* trial_rules,
                                      std::span<const Shape> fixed_metal, std::span<const std::vector<Shape>> physical_pin_unions,
                                      bool require_route_pair) {
  Route_connectivity out;
  try {
    if (require_route_pair && (net.connections.empty() || net.wires.empty())) {
      throw std::runtime_error("missing endpoints or route");
    }
    Routing_occupancy   index(fp.dbu);
    Index_union_find    graph;
    std::vector<size_t> nodes;
    const auto          append = [&](const Shape& s) {
      const auto node = graph.add();
      if (tech.layers.contains(s.layer)) {
        for (auto id : index.query(s.layer, s.rect, 0)) {
          if (s.rect.touches(index.at(id).shape.rect)) {
            graph.merge(node, nodes[id]);
          }
        }
        const auto id = index.insert({s, {}});
        if (id != nodes.size()) {
          throw std::runtime_error("connectivity index mismatch");
        }
        nodes.push_back(node);
      } else if (!tech.cut_layers.contains(s.layer)) {
        throw std::runtime_error("unknown connectivity layer");
      }
      return node;
    };
    const auto connect_via = [&](std::span<const Shape> shapes, const Route_point& at) {
      // append allocates one graph node per shape, in the decoder's order.
      const size_t first = graph.size();
      for (const auto& s : shapes) {
        append({s.layer, s.rect.translated(at.x, at.y)});
      }
      bool has_cut = false;
      for (size_t i = 0; i < shapes.size(); ++i) {
        if (tech.layers.contains(shapes[i].layer)) {
          continue;
        }
        has_cut = true;
        std::set<std::string> reached;
        for (size_t j = 0; j < shapes.size(); ++j) {
          if (tech.layers.contains(shapes[j].layer) && shapes[i].rect.overlaps(shapes[j].rect)) {
            reached.insert(shapes[j].layer);
            graph.merge(first + i, first + j);
          }
        }
        if (reached.size() != 2) {
          throw std::runtime_error("cut does not contact both via landings");
        }
      }
      if (!has_cut) {
        throw std::runtime_error("invalid via stack");
      }
    };
    visit_route_pieces(tech, fp, net, append, connect_via, false, trial_rules);
    for (const auto& shape : fixed_metal) {
      if (!tech.layers.contains(shape.layer) || shape.rect.empty()) {
        throw std::runtime_error("unsupported fixed conductor shape");
      }
      const auto rect = snapped_dbu(shape.rect, 1e-6);
      if (!rect) {
        throw std::runtime_error("fractional fixed conductor geometry");
      }
      append({shape.layer, *rect});
    }
    if (require_route_pair && !graph.size()) {
      throw std::runtime_error("route has no metal");
    }
    std::optional<Route_components> local;
    if (!components && (require_route_pair || !net.connections.empty())) {
      local.emplace(fp);
      components = &*local;
    }
    if (components && !components->matches(fp)) {
      throw std::invalid_argument("component index does not match routing floorplan");
    }
    if (require_route_pair && !components->needs_route(tech, net)) {
      throw std::runtime_error("missing endpoints or route");
    }
    const auto append_pin = [&](std::span<const Shape> shapes, const auto& transform) {
      if (shapes.empty()) {
        throw std::runtime_error("empty endpoint pin");
      }
      const auto pin_node = graph.add();
      bool       metal    = false;
      for (const auto& s : shapes) {
        // A cut inside a pin (ASAP7 XOR/XNOR/ICG: a V1 joining the pin's M1 and M2 parts) is internal to the cell:
        // the pin is one node already, so the cut adds nothing a route can land on.
        if (tech.cut_layers.contains(s.layer) && !s.rect.empty()) {
          continue;
        }
        if (!tech.layers.contains(s.layer) || s.rect.empty()) {
          throw std::runtime_error("unsupported endpoint pin shape");
        }
        metal = true;
        const auto r = snapped_dbu(transform(s.rect), 1e-6);
        if (!r) {
          throw std::runtime_error("fractional endpoint geometry");
        }
        graph.merge(pin_node, append({s.layer, *r}));
      }
      if (!metal) {
        throw std::runtime_error("endpoint pin has no metal shape");
      }
    };
    for (const auto& endpoint : net.connections) {
      if (endpoint.instance == "PIN") {
        const Terminal* terminal = nullptr;
        for (const auto& candidate : fp.terminals) {
          if (candidate.name == endpoint.pin) {
            if (terminal) {
              throw std::runtime_error("duplicate terminal name");
            }
            terminal = &candidate;
          }
        }
        if (!terminal || terminal->status == Status::UNPLACED) {
          throw std::runtime_error("missing or unplaced terminal endpoint");
        }
        append_pin(terminal->shapes,
                   [&](const Rect& r) { return orient_rect(r, 0, 0, terminal->orientation).translated(terminal->x, terminal->y); });
        continue;
      }
      const auto found = components->find(endpoint.instance);
      if (found == components->end()) {
        throw std::runtime_error("unsupported non-cell endpoint");
      }
      const auto& cell   = *found->second;
      const auto& master = tech.macros.at(cell.macro);
      if (master.virtual_proxy || cell.place.status == Status::UNPLACED) {
        throw std::runtime_error("unphysical endpoint");
      }
      const auto& pin = master.pins.at(endpoint.pin);
      for (size_t port = 0; port < pin.access_count(); ++port) {
        append_pin(pin.access_shapes(port), [&](const Rect& r) { return placed_rect(master, cell.place, fp.dbu, r); });
      }
    }
    for (const auto& pin : physical_pin_unions) {
      append_pin(pin, [](const Rect& rect) { return rect; });
    }
    if (!graph.size()) {
      throw std::runtime_error("route has no metal");
    }
    for (size_t i = 0; i < graph.size(); ++i) {
      out.components += graph.find(i) == i;
    }
    out.connected = out.components == 1;
    if (!out.connected) {
      out.reason = "disconnected route or endpoint";
    }
  } catch (const std::exception& e) {
    out.reason = e.what();
  }
  return out;
}
}  // namespace

Route_connectivity check_route_connectivity(const Technology& tech, const Floorplan& fp, const Net& net,
                                            const Route_components* components, const Route_width_rules* trial_rules) {
  return check_connectivity(tech, fp, net, components, trial_rules, {}, {}, true);
}

Route_connectivity check_conductor_connectivity(const Technology& tech, const Floorplan& fp, std::span<const Route_path> paths,
                                                std::span<const Shape>              fixed_metal,
                                                std::span<const std::vector<Shape>> physical_pin_unions,
                                                const Route_width_rules*            trial_rules) {
  Net conductors;
  if (!paths.empty()) {
    conductors.wires.push_back({
        "ROUTED",
        {paths.begin(), paths.end()}
    });
  }
  return check_connectivity(tech, fp, conductors, nullptr, trial_rules, fixed_metal, physical_pin_unions, false);
}
}  // namespace livehd::physical
