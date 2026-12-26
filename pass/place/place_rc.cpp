// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "place_internal.hpp"

// Wire RC and wire trees estimated from a placement (the timing view of the GP).
namespace livehd::placement {
namespace {
// The numerical RC step consumes only an immutable pin-ID layout and arrays.
// Named timing adapters below bind the already-existing endpoint labels later.
struct Numeric_rc_snapshot {
  struct Fresh {
    Rc_geometry geometry;
    Rc_cache::Built built;
  };
  Rc_cache::Snapshot cache;
  std::vector<Fresh> fresh;
  uint64_t identity = 0;

  template <class F>
  void each_net(F&& f) const {
    for (const auto& entry : fresh) {
      f(entry.geometry, entry.built);
    }
    for (const auto& entry : cache.nets) {
      f(entry->geometry, *entry->built);
    }
  }
};
uint64_t rc_double_bits(double value) { return std::bit_cast<uint64_t>(value == 0 ? 0.0 : value); }
// The pins of cells below their access stacks (add_pin_access). `cell` says of a pin whether it is one.
template <class Cell>
void add_access(Steiner_net& tree, const Pin_access& access, size_t pins, Cell&& cell) {
  const double ohm = access.ohm(pins - 1);
  for (auto& edge : tree.edges) {
    for (const auto i : {edge.from, edge.to}) {
      if (i < pins && cell(i)) {
        tree.node_cap_ff[i] += access.landing_ff;
        edge.resistance_ohm += ohm;
      }
    }
  }
}
Numeric_rc_snapshot estimate_numeric_rc(const Geometry_view& geometry, const Rc_policy& policy, const Rc_policy& clock_policy, bool use_clock_rc, bool full,
                                        Rc_cache* cache, double unplaced_utilization) {
  const auto& v = geometry.view;
  const auto& design = geometry.design;
  std::vector<Rc_geometry> nets;
  nets.reserve(v.drivers.size());
  for (size_t net = 0; net < v.drivers.size(); ++net) {
    const int begin = design.flat_net2pin_start[net], end = design.flat_net2pin_start[net + 1];
    if (end - begin < 2) {
      continue;
    }
    Rc_geometry g;
    g.clock = use_clock_rc && v.ignored.clock_nets.at(net);
    g.driver = static_cast<Rc_pin_id>(begin);  // make_arrays puts the driver first
    g.pins.reserve(end - begin);
    for (int p = begin; p < end; ++p) {
      const auto node = design.pin2node[p];
      const auto offset = geometry.pin_offset(p);
      g.pins.emplace_back(static_cast<Rc_pin_id>(p), geometry.pin_position(p, offset));
      if (size_t(node) < v.cells.size()) {
        const auto pose = geometry.pose(node);
        for (const uint64_t field : {v.rc_pin_types[p], uint64_t(pose.width), uint64_t(pose.height), uint64_t(pose.orientation), rc_double_bits(offset.first),
                                     rc_double_bits(offset.second)}) {
          g.load_identity = hash_util::combine64(g.load_identity, field);
        }
      }
    }
    nets.push_back(std::move(g));
  }
  std::vector<Rc_pin_id> counted;
  if (unplaced_utilization > 0) {
    counted.assign(design.node_x.size(), std::numeric_limits<Rc_pin_id>::max());
  }
  const auto wires = [&](const Rc_geometry& g, const Rc_policy& p) {
    if (unplaced_utilization > 0 && std::ranges::any_of(p.per_um, [](double value) { return value > 0; }) && std::ranges::any_of(g.pins, [&](const auto& pin) {
          const auto node = size_t(design.pin2node[pin.first]);
          return node < v.cells.size() ? v.cells[node].place.status == Status::UNPLACED : v.fp.terminals.at(node - v.terminal_begin).status == Status::UNPLACED;
        })) {
      size_t cells = 0, ports = 0;
      double area = 0;
      for (const auto& [pin, xy] : g.pins) {
        const auto node = size_t(design.pin2node[pin]);
        if (counted[node] == g.driver) {
          continue;
        }
        counted[node] = g.driver;
        if (node < v.cells.size()) {
          ++cells;
          const auto& pose = v.cells[node].place;
          area += (pose.width / p.dbu) * (pose.height / p.dbu);
        } else {
          ++ports;
        }
      }
      const auto fanout = g.pins.size() - 1;
      const double row = design.layout.row_height / p.dbu;
      Rc_cache::Built result;
      result.approximate = true;
      auto& tree = result.rc;
      tree.wire_length_um = ph::footprint_wire_length(fanout, ph::endpoint_footprint(area, cells, ports, row * row), unplaced_utilization);
      const ph::Wire_sharing share;
      const double ohm_um = (p.per_um[0] + p.per_um[2]) * .5, ff_um = (p.per_um[1] + p.per_um[3]) * .5;
      const ph::Wire_trunk trunk(tree.wire_length_um / share.ways(fanout) * ohm_um, tree.wire_length_um * ff_um, fanout, share);
      const auto junction = static_cast<unsigned>(fanout > 1 ? g.pins.size() : 0);
      tree.node_cap_ff.assign(g.pins.size(), trunk.reader_ff);
      tree.node_cap_ff[0] = trunk.driver_ff;
      if (junction) {
        tree.node_cap_ff.push_back(trunk.junction_ff);
        tree.edges.push_back({0, junction, trunk.trunk_ohm});
      }
      for (unsigned i = 1; i < g.pins.size(); ++i) {
        tree.edges.push_back({junction, i, trunk.branch_ohm});
      }
      return result;
    }
    std::vector<std::pair<double, double>> xy;
    xy.reserve(g.pins.size());
    size_t driver = 0;
    for (size_t i = 0; i < g.pins.size(); ++i) {
      xy.push_back(g.pins[i].second);
      if (g.pins[i].first == g.driver) {
        driver = i;
      }
    }
    Rc_cache::Built result;
    result.rc = steiner_net(xy, driver, p.per_um, p.dbu, &result.approximate);
    return result;
  };
  const auto build = [&](const Rc_geometry& g, const Rc_policy& p) {
    auto result = wires(g, p);
    if (p.access.any()) {
      add_access(result.rc, p.access, g.pins.size(), [&](size_t i) { return size_t(design.pin2node[g.pins[i].first]) < v.cells.size(); });
    }
    return result;
  };
  initialize_flute_tables();
  Numeric_rc_snapshot result;
  if (cache) {
    result.cache = cache->update(v.rc_layout, std::move(nets), policy, build, &clock_policy);
  } else {
    result.fresh.reserve(nets.size());
    for (auto& net : nets) {
      auto tree = build(net, net.clock ? clock_policy : policy);
      result.fresh.push_back({std::move(net), std::move(tree)});
    }
  }
  // Version the numerical identity independently of the historical text hash.
  // The layout's caller-supplied identity makes dense ordinals safe across runs;
  // live RC cache entries additionally belong to this exact layout generation.
  auto hash = hash_util::combine64(0x72635f70696e7632ULL, v.rc_layout->identity);
  const auto mix = [&](uint64_t value) { hash = hash_util::combine64(hash, value); };
  mix(full);
  mix(rc_double_bits(policy.dbu));
  for (const auto value : policy.per_um) {
    mix(rc_double_bits(value));
  }
  result.each_net([&](const Rc_geometry& g, const Rc_cache::Built& built) {
    mix(g.driver);
    mix(g.pins.size());
    for (const auto& [pin, xy] : g.pins) {
      mix(pin);
      mix(rc_double_bits(xy.first));
      mix(rc_double_bits(xy.second));
    }
    const auto& tree = built.rc;
    mix(tree.node_cap_ff.size());
    for (const auto cap : tree.node_cap_ff) {
      mix(rc_double_bits(cap));
    }
    mix(tree.edges.size());
    for (const auto& edge : tree.edges) {
      mix(edge.from);
      mix(edge.to);
      mix(rc_double_bits(edge.resistance_ohm));
    }
  });
  result.identity = hash;
  return result;
}
template <class PinLabel>
ph::Rc_net export_tree(const Steiner_net& tree, Pin_label driver, size_t pins, PinLabel label) {
  ph::Rc_net net;
  net.driver = driver;
  net.wire_length_um = tree.wire_length_um;
  net.nodes.reserve(tree.node_cap_ff.size());
  for (size_t i = 0; i < tree.node_cap_ff.size(); ++i) {
    net.nodes.push_back({i < pins ? label(i) : Pin_label(), tree.node_cap_ff[i]});
  }
  net.edges.reserve(tree.edges.size());
  for (const auto& edge : tree.edges) {
    net.edges.push_back({edge.from, edge.to, edge.resistance_ohm});
  }
  return net;
}
// Compatibility boundary for the existing named OpenTimer/physical feedback
// interface. Labels already belong to the placement view; RC never builds,
// compares, hashes or retains them. Tree pins are its input IDs, followed by
// unlabeled junctions, so binding is a vector lookup without a name map.
std::shared_ptr<ph::Parasitics> bind_rc_timing(const Numeric_rc_snapshot& snapshot, const View& v, bool approximate) {
  auto result = std::make_shared<ph::Parasitics>();
  result->approximate = approximate;
  result->identity = std::format("{:016x}", snapshot.identity);
  result->nets.reserve(snapshot.fresh.size() + snapshot.cache.nets.size());
  const auto label = [&](Rc_pin_id id) { return Pin_label(v.pins[id].instance, v.pins[id].pin); };
  snapshot.each_net([&](const Rc_geometry& g, const Rc_cache::Built& built) {
    const auto& tree = built.rc;
    auto net = export_tree(tree, label(g.driver), g.pins.size(), [&](size_t i) { return label(g.pins[i].first); });
    result->approximate |= built.approximate;
    result->nets.push_back(std::move(net));
  });
  return result;
}
}  // namespace
namespace place_impl {
Wire_span placed_wire_span(const dp::Design& d, const double* x, const double* y) {
  Wire_span total{};
  for (size_t net = 0; net + 1 < d.flat_net2pin_start.size(); ++net) {
    double xl = 1e300, xh = -1e300, yl = 1e300, yh = -1e300;
    const int begin = d.flat_net2pin_start[net], end = d.flat_net2pin_start[net + 1];
    if (end - begin < 2) {
      continue;
    }
    for (int k = begin; k < end; ++k) {
      const int p = d.flat_net2pin[k], node = d.pin2node[p];
      const double px = x[node] + d.pin_offset_x[p], py = y[node] + d.pin_offset_y[p];
      xl = std::min(xl, px);
      xh = std::max(xh, px);
      yl = std::min(yl, py);
      yh = std::max(yh, py);
    }
    total[0] += xh - xl;
    total[1] += yh - yl;
  }
  return total;
}
Net_wire_rc placement_wire_rc(const View& view, const dp::Design& design, const ph::Technology& tech, const Options& options) {
  Clock_wire_context context{&view.fp, options.clock_coupling.get()};
  if (options.uses_clock_coupling() && !design.flat_net2pin.empty()
      && (!options.timing_seed
          || (std::ranges::none_of(view.cells, [](const auto& c) { return c.place.status == Status::UNPLACED; })
              && std::ranges::none_of(view.fp.terminals, [](const auto& t) { return t.status == Status::UNPLACED; })))) {
    context.placed_span = placed_wire_span(design, design.node_x.data(), design.node_y.data());
  }
  auto wire = options.net_wire(tech, context);
  wire.clock = Wire_rc(dominant_clock_rc(wire, view.fp));  // one clock model, with the clock nets' NDR spacing
  return wire;
}
}  // namespace place_impl
namespace {
void write_wire_provenance(const Net_wire_rc& wire, const Options& options) {
  const double horizontal_r = wire.signal.horizontal_r, horizontal_c = wire.signal.horizontal_c;
  const double vertical_r = wire.signal.vertical_r, vertical_c = wire.signal.vertical_c;
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
  json.StartObject();
  json.Key("model");
  json.String(options.timing_seed ? "unplaced_footprints_or_placed_Steiner_RC" : "estimated_driver_aware_Steiner_RC");
  json.Key("rc_pessimism");
  json.Double(options.rc_pessimism);
  json.Key("wire_r_c_scale");
  json.Double(std::sqrt(options.rc_pessimism));
  json.Key("source");
  json.String(wire.signal.source.c_str());
  json.Key("resistance_units");
  json.String("ohm_per_um");
  json.Key("capacitance_units");
  json.String("fF_per_um");
  for (auto [key, value] : {
           std::pair{"horizontal_r", horizontal_r},
           {"horizontal_c", horizontal_c},
           {  "vertical_r",   vertical_r},
           {  "vertical_c",   vertical_c}
  }) {
    json.Key(key);
    json.Double(value);
  }
  if (options.clock_tree) {
    json.Key("clock_source");
    json.String(wire.clock.source.c_str());
    json.Key("clock_horizontal_r");
    json.Double(wire.clock.horizontal_r);
    json.Key("clock_horizontal_c");
    json.Double(wire.clock.horizontal_c);
    json.Key("clock_vertical_r");
    json.Double(wire.clock.vertical_r);
    json.Key("clock_vertical_c");
    json.Double(wire.clock.vertical_c);
  }
  json.EndObject();
  std::ofstream out(options.output_dir + "/wire_rc.json");
  if (!(out << buffer.GetString() << '\n')) {
    throw std::runtime_error("cannot write technology RC provenance");
  }
}
// The RC of a placement at the fidelity `full` rather than options.full: a partial checkpoint estimate needs no copy
// of the options.
std::shared_ptr<ph::Parasitics> estimate_rc_with(const Geometry_view& geometry, const ph::Technology& tech, const Options& options, bool full,
                                                 ph::Pin_locations* pin_locations, Rc_cache* cache, Rc_reuse_stats* reuse, bool provenance) {
  const auto& v = geometry.view;
  const auto wire = placement_wire_rc(v, geometry.design, tech, options);
  if (provenance) {
    write_wire_provenance(wire, options);
  }
  const Rc_policy policy{per_um(wire.signal), double(tech.dbu), wire.signal.source, wire.signal.access};
  const Rc_policy clock_policy{per_um(wire.clock), double(tech.dbu), wire.clock.source, wire.clock.access};
  const auto numeric = estimate_numeric_rc(geometry, policy, clock_policy, options.clock_tree, full, cache, options.timing_seed ? options.utilization : 0);
  if (reuse) {
    *reuse = numeric.cache.stats;
  }
  if (pin_locations) {
    numeric.each_net([&](const Rc_geometry& g, const Rc_cache::Built&) {
      for (const auto& [id, xy] : g.pins) {
        pin_locations->emplace(Pin_label(v.pins[id].instance, v.pins[id].pin), xy);
      }
    });
  }
  return bind_rc_timing(numeric, v, !full);
}
}  // namespace
namespace place_impl {
std::shared_ptr<ph::Parasitics> estimate_rc(const Geometry_view& geometry, const ph::Technology& tech, const Options& options, ph::Pin_locations* pin_locations,
                                            Rc_cache* cache, Rc_reuse_stats* reuse, bool provenance) {
  return estimate_rc_with(geometry, tech, options, options.full, pin_locations, cache, reuse, provenance);
}
std::shared_ptr<ph::Parasitics> estimate_partial_rc(const Geometry_view& geometry, const ph::Technology& tech, const Options& options,
                                                    ph::Pin_locations* pin_locations, Rc_cache* cache, Rc_reuse_stats* reuse, bool provenance) {
  return estimate_rc_with(geometry, tech, options, false, pin_locations, cache, reuse, provenance);
}
std::shared_ptr<Tree_cache> make_tree_cache(const Geometry_view& geometry) {
  const auto& v = geometry.view;
  const auto& design = geometry.design;
  auto cache = std::make_shared<Tree_cache>();
  auto topology = std::make_shared<timing::fast::Tree_topology>();
  cache->skeleton = std::make_shared<ph::Parasitics>();
  cache->skeleton->identity = "tree-skeleton";
  cache->skeleton->approximate = true;
  topology->net_pin_start.push_back(0);
  for (size_t net = 0; net < v.drivers.size(); ++net) {
    const int begin = design.flat_net2pin_start[net], end = design.flat_net2pin_start[net + 1];
    if (end - begin < 2) {
      continue;
    }
    const auto& driver = v.drivers[net];
    int found = -1;
    for (int p = begin; p < end; ++p) {
      topology->pin_label.emplace_back(v.pins[p].instance, v.pins[p].pin);
      if (found < 0 && v.pins[p].instance == driver.instance && v.pins[p].pin == driver.pin) {
        found = p - begin;
      }
    }
    if (found < 0) {
      throw std::invalid_argument("Steiner RC requires a driver pin");
    }
    topology->driver_index.push_back(static_cast<uint32_t>(found));
    topology->net_pin_start.push_back(static_cast<uint32_t>(topology->pin_label.size()));
    cache->tree_net.push_back(static_cast<uint32_t>(net));
    cache->skeleton->nets.emplace_back();
    cache->skeleton->nets.back().driver = Pin_label(driver.instance, driver.pin);
  }
  cache->nets.resize(cache->tree_net.size());
  cache->topology = std::move(topology);
  return cache;
}
timing::fast::Wire_trees estimate_wire_trees(const Geometry_view& geometry, const ph::Technology& tech, const Options& options, Tree_cache& cache,
                                             ph::Parasitics* named, ph::Pin_locations* pin_locations, const Timing_feedback& previous) {
  const auto& v = geometry.view;
  const auto& design = geometry.design;
  const auto wire = placement_wire_rc(v, design, tech, options);
  if (named) {
    write_wire_provenance(wire, options);
  }
  auto identity = hash_util::combine64(0x67705f74726565ULL, v.rc_layout->identity);
  timing::fast::Wire_trees trees;
  if (named) {
    named->approximate = true;  // a GP checkpoint
    named->nets.reserve(cache.tree_net.size());
  } else {
    trees.topology = cache.topology;
    trees.node_start.reserve(cache.tree_net.size() + 1);
    trees.edge_start.reserve(cache.tree_net.size() + 1);
    trees.node_start.push_back(0);
    trees.edge_start.push_back(0);
    trees.node_cap_ff.reserve(cache.topology->pin_label.size() * 2);
    trees.edges.reserve(cache.topology->pin_label.size() * 2);
  }
  initialize_flute_tables();
  std::vector<std::pair<double, double>> xy;
  std::vector<float> criticality, pin_caps_ff;
  Steiner_net accessed;
  for (size_t k = 0; k < cache.tree_net.size(); ++k) {
    const auto net = cache.tree_net[k];
    const int begin = design.flat_net2pin_start[net], end = design.flat_net2pin_start[net + 1];
    xy.clear();
    for (int p = begin; p < end; ++p) {
      xy.push_back(geometry.pin_position(p, geometry.pin_offset(p)));
    }
    criticality.clear();
    pin_caps_ff.clear();
    if (options.refine_critical_trees && end - begin <= 32) {
      for (int p = begin; p < end; ++p) {
        const auto& pin = v.pins[p];
        const auto rank = previous.pin_rank(pin.instance, pin.pin);
        criticality.push_back(rank.criticality);
        pin_caps_ff.push_back(rank.capacitance_ff);
      }
    }
    const auto driver = cache.topology->driver_index[k];
    const auto& used = options.clock_tree && v.ignored.clock_nets.at(net) ? wire.clock : wire.signal;
    const auto* moved = &cache.nets[k].update(xy, driver, per_um(used), tech.dbu, criticality, pin_caps_ff);
    if (used.access.any()) {
      accessed = *moved;
      add_access(accessed, used.access, xy.size(), [&](size_t i) { return size_t(design.pin2node[begin + i]) < v.cells.size(); });
      moved = &accessed;
    }
    const auto& tree = *moved;
    if (named) {
      const auto label = [&](size_t pin) { return cache.topology->pin_label[cache.topology->net_pin_start[k] + pin]; };
      named->nets.push_back(export_tree(tree, label(driver), xy.size(), label));
      for (size_t i = 0; i < xy.size(); ++i) {
        if (pin_locations) {
          pin_locations->emplace(label(i), xy[i]);
        }
        identity = hash_util::combine64(identity, rc_double_bits(xy[i].first));
        identity = hash_util::combine64(identity, rc_double_bits(xy[i].second));
      }
      for (const auto cap : tree.node_cap_ff) {
        identity = hash_util::combine64(identity, rc_double_bits(cap));
      }
      for (const auto& edge : tree.edges) {
        identity = hash_util::combine64(identity, (uint64_t(edge.from) << 32) | edge.to);
        identity = hash_util::combine64(identity, rc_double_bits(edge.resistance_ohm));
      }
      continue;
    }
    for (const auto cap : tree.node_cap_ff) {
      trees.node_cap_ff.push_back(static_cast<float>(cap));
    }
    for (const auto& edge : tree.edges) {
      trees.edges.push_back({edge.from, edge.to, static_cast<float>(edge.resistance_ohm)});
    }
    trees.node_start.push_back(static_cast<uint32_t>(trees.node_cap_ff.size()));
    trees.edge_start.push_back(static_cast<uint32_t>(trees.edges.size()));
  }
  if (named) {
    named->identity = std::format("{:016x}", identity);
  }
  return trees;
}
// Attach the view's cell poses and IO terminal positions to its RC estimate,
// as timing and repair consumers of a placement checkpoint expect them.
void record_poses(ph::Parasitics& rc, const Geometry_view& geometry) {
  const auto& v = geometry.view;
  for (size_t i = 0; i < v.cells.size(); ++i) {
    const auto& c = v.cells[i];
    const auto pose = geometry.pose(i);
    rc.cells.push_back({c.name, pose.x, pose.y, static_cast<unsigned>(pose.orientation), c.macro, pose.width, pose.height});
  }
  for (const auto& t : v.fp.terminals) {
    rc.terminals.push_back({t.name, t.x, t.y});
  }
}
}  // namespace place_impl
}  // namespace livehd::placement
