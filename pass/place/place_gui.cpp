// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "place_internal.hpp"

// The interactive placer: GUI scenes, maps, timing queries, scoped legalization and repair, forks, and the frozen-owner server.
namespace livehd::placement {
namespace place_impl {
std::shared_ptr<const gui::Scene> gui_scene(const View& v, const ph::Technology& tech, const std::string& phase, const Options& options) {
  auto scene = std::make_shared<gui::Scene>();
  const auto& d = v.design;
  scene->phase = phase;
  scene->clock_arrival_targets = options.clock_arrival_targets;
  if (v.chunk_plan) {
    scene->chunk_plan = *v.chunk_plan;
  }
  const auto membership = v.chunk_homes ? chunk_membership(v, *v.chunk_homes) : std::vector<std::string_view>(v.cells.size());
  scene->chunk_results = v.chunk_results;
  const auto limits = dead_space_limits(v, tech, d, options.macro_dead_space.value_or(Dead_space_options{}));
  scene->dead_pitch = limits.pitch;
  scene->dead_narrow_x = limits.narrow_x;
  scene->dead_narrow_y = limits.narrow_y;
  scene->dead_min_area = limits.min_area;
  scene->dead_pocket_fraction = limits.pocket_fraction;
  for (const auto& r : d.routing_exclusions) {
    scene->exclusions.push_back({r[0], r[1], r[2], r[3]});
  }
  scene->halo_x = v.halo_x;
  scene->halo_y = v.halo_y;
  scene->channel_x = v.channel_x;
  scene->channel_y = v.channel_y;
  scene->row_height = d.layout.row_height;
  scene->site_width = d.layout.site_width;
  scene->design = v.fp.design;
  scene->dbu_per_um = tech.dbu;
  scene->die = {d.layout.xl, d.layout.yl, d.layout.xh, d.layout.yh};
  scene->frame_die = {v.fp.die.xl, v.fp.die.yl, v.fp.die.xh, v.fp.die.yh};
  // Every instance counts, fixed macros and memory proxies too (a core they cannot be packed into dies at the next
  // restart): the cells by body, the macros by body plus the spacing the packing keeps between two of them.
  {
    const double sx = double(std::max(v.channel_x, 2 * v.halo_x)), sy = double(std::max(v.channel_y, 2 * v.halo_y));
    for (size_t i = 0; i < v.cells.size() && i < d.node_size_x.size(); ++i) {
      const double w = d.node_size_x[i], h = d.node_size_y[i];
      if (d.placement_mask(i) != dp::PlacementMask::none) {
        continue;
      }
      scene->cell_area += w * h;
      if (i < d.node_macro.size() && d.node_macro[i]) {
        scene->macro_area += (w + sx) * (h + sy);
      }
    }
  }
  // Canonical graph identities remain comparable when the placer reorders
  // cells between phases. A name is length-delimited, including literal separators.
  auto hash_field = [](uint64_t seed, std::string_view field) { return hash_text(field, hash_util::fnv1a64_u64(field.size(), seed)); };
  std::map<std::string_view, std::string_view> masters;
  for (const auto& cell : v.cells) {
    masters.emplace(cell.name.str(), cell.macro.str());
  }
  scene->masters_hash = hash_util::kFnv1a64_offset;
  for (const auto& [name, master] : masters) {
    scene->masters_hash = hash_field(hash_field(scene->masters_hash, name), master);
  }
  scene->topology_hash = hash_util::kFnv1a64_offset;
  const auto endpoint_hash = [&](const Endpoint& p) {
    return hash_field(hash_field(hash_util::fnv1a64_u64(p.constant, hash_util::kFnv1a64_offset), p.instance.str()), p.pin.str());
  };
  for (const auto& [driver, sinks] : v.nets) {
    std::vector<uint64_t> endpoints;
    for (const auto& p : sinks) {
      endpoints.push_back(endpoint_hash(p));
    }
    std::ranges::sort(endpoints);
    auto h = hash_util::fnv1a64_u64(endpoint_hash(driver), scene->topology_hash);
    h = hash_util::fnv1a64_u64(endpoints.size(), h);
    for (const auto p : endpoints) {
      h = hash_util::fnv1a64_u64(p, h);
    }
    scene->topology_hash = h;
  }
  scene->nodes.reserve(d.node_x.size());
  // Registers: instances with a sink on a net that carries the clock role.
  std::unordered_set<std::string> clocked;
  for (const auto& [driver, sinks] : v.nets) {
    const auto& roles = driver.instance == "PIN" ? v.prects.clock_ports : v.prects.clock_pins;
    if (roles.contains(driver.label())) {
      for (const auto& sink : sinks) {
        if (sink.instance != "PIN") {
          clocked.insert(sink.instance);
        }
      }
    }
  }
  std::unordered_map<uint64_t, std::pair<uint32_t, uint32_t>> sources;  // source id -> file id, line
  std::unordered_map<std::string, uint32_t> source_files;               // file -> id
  for (size_t i = 0; i < d.node_x.size(); ++i) {
    gui::Node n;
    n.w = d.node_size_x[i];
    n.h = d.node_size_y[i];
    if (i < v.cells.size()) {
      n.name = v.cells[i].name;
      n.master = v.cells[i].macro;
      if (const auto found = v.external_macro_names.find(n.name); found != v.external_macro_names.end()) {
        n.external_name = found->second;
      }
      n.orient = ph::orientation_name(d.node_orientation.empty() || ph::swaps_axes(v.cells[i].place.orientation) ? v.cells[i].place.orientation
                                                                                                                 : physical_orientation(d.node_orientation[i]));
      if (const auto m = tech.macros.find(n.master); m != tech.macros.end()) {
        n.klass = m->second.klass;
      }
      n.pins = i + 1 < d.flat_node2pin_start.size() ? uint32_t(d.flat_node2pin_start[i + 1] - d.flat_node2pin_start[i]) : 0;
      n.seq = clocked.contains(v.cells[i].name);
      n.movable = int(i) < d.num_movable;
      const bool macro = i < d.node_macro.size() && d.node_macro[i];
      n.kind = macro ? (n.movable ? gui::Kind::macro : gui::Kind::fixed) : gui::Kind::cell;
      // Where the cell comes from in the source: what `src:FILE:LINE` targets and `find by=src` read.
      if (const auto& cell_node = v.cells[i].node; !cell_node.is_invalid()) {
        if (const auto sid = cell_node.attr(hhds::attrs::srcid); sid.has() && sid.get()) {
          const auto [known, fresh] = sources.try_emplace(uint64_t(sid.get()));
          if (fresh) {
            const auto span = cell_node.get_graph()->source_locator().resolve_spans(static_cast<hhds::SourceId>(sid.get())).primary;
            if (!span.is_null() && !span.file.empty()) {
              const auto [file, added] = source_files.try_emplace(span.file, uint32_t(scene->source_files.size()) + 1);
              if (added) {
                scene->source_files.push_back(span.file);
              }
              known->second = {file->second, span.start_line.value_or(0)};
            }
          }
          n.source_file_id = known->second.first;
          n.source_line = known->second.second;
        }
      }
      if (macro) {
        n.group = v.cells[i].block;
        const auto& master = tech.macros.at(n.master);
        if (!ph::swaps_axes(v.cells[i].place.orientation) && (d.node_orientation_fixed.empty() || !d.node_orientation_fixed[i])) {
          n.allowed_orientations = {"N"};
          if (master.symmetry_y) {
            n.allowed_orientations.emplace_back("FN");
          }
          if (master.symmetry_x) {
            n.allowed_orientations.emplace_back("FS");
          }
          if (master.symmetry_x && master.symmetry_y) {
            n.allowed_orientations.emplace_back("S");
          }
        }
        std::map<std::string, std::vector<int>> connected;
        for (int j = d.flat_node2pin_start[i]; j < d.flat_node2pin_start[i + 1]; ++j) {
          const auto p = d.flat_node2pin[j], net = d.pin2net[p];
          auto& logic = connected[std::string(v.pins[p].pin.str())];
          for (int k = d.flat_net2pin_start[net]; k < d.flat_net2pin_start[net + 1]; ++k) {
            const auto target = d.pin2node[d.flat_net2pin[k]];
            if (size_t(target) < v.cells.size() && !d.node_macro[target]) {
              logic.push_back(target);
            }
          }
          std::ranges::sort(logic);
          logic.erase(std::unique(logic.begin(), logic.end()), logic.end());
        }
        for (const auto& [name, pin] : master.pins) {
          if (pin.shapes.empty() || pin.use == "POWER" || pin.use == "GROUND") {
            continue;
          }
          const auto [x, y] = placement_pin_offset(master, name, v.cells[i].place.orientation, tech.dbu);
          n.signal_pins.push_back({name, x, y, std::move(connected[name])});
        }
      }
    } else if (i < v.terminal_begin) {
      n.name = "blockage#" + std::to_string(i);
      n.kind = gui::Kind::blockage;
      n.movable = false;
    } else {
      n.name = v.fp.terminals.at(i - v.terminal_begin).name;
      n.master = "PIN";
      n.kind = gui::Kind::io;
      n.movable = false;
    }
    if (d.placement_mask(i) != dp::PlacementMask::none) {
      n.kind = gui::Kind::blockage;
      n.exclusion = d.placement_mask(i) == dp::PlacementMask::hard;
    }
    if (i < membership.size() && !membership[i].empty()) {
      scene->chunk_members[std::string(membership[i])].push_back(int(i));
    }
    scene->nodes.push_back(std::move(n));
  }
  if (!d.centroid_groups.empty()) {  // FP candidates / frozen macro-stage targets, by group name
    const auto samples = dp::detail::centroid_summary(d);
    for (size_t g = 0; g < d.centroid_groups.size() && g < samples.size(); ++g) {
      scene->groups[d.centroid_groups[g].name] = d.centroid_groups[g].nodes;
      scene->centroids.push_back({d.centroid_groups[g].name, samples[g].x, samples[g].y, samples[g].radius, true});
    }
  }
  for (const auto& [id, nodes] : v.centroid_view) {  // authored centroids and PCRS leaf groups: a point with its members
    double area = 0, cx = 0, cy = 0;
    for (const int node : nodes) {
      const double a = d.node_size_x[node] * d.node_size_y[node];
      area += a;
      cx += a * (d.node_x[node] + d.node_size_x[node] / 2);
      cy += a * (d.node_y[node] + d.node_size_y[node] / 2);
    }
    if (area <= 0) {
      continue;
    }
    cx /= area;
    cy /= area;
    double spread = 0;
    for (const int node : nodes) {
      spread = std::max(spread, std::hypot(d.node_x[node] + d.node_size_x[node] / 2 - cx, d.node_y[node] + d.node_size_y[node] / 2 - cy));
    }
    scene->groups["rec:" + id] = nodes;
    scene->centroids.push_back({"rec:" + id, cx, cy, spread, true});
  }
  if (!d.flat_node2pin_start.empty() && !d.flat_net2pin_start.empty()) {
    std::vector<int> drivers(d.flat_net2pin_start.size() - 1, -1);
    for (size_t net = 0; net < drivers.size(); ++net) {
      const int begin = d.flat_net2pin_start[net];
      if (begin == d.flat_net2pin_start[net + 1] || (net < v.ignored.ignored.size() && v.ignored.ignored[net])) {
        continue;
      }
      const int pin = d.flat_net2pin[begin];
      if (!v.undirected_edges.contains(v.pins[pin])) {
        drivers[net] = pin;
      }
    }
    for (size_t node = 0; node < scene->nodes.size(); ++node) {
      const size_t start = scene->fanin_nodes.size();
      scene->fanin_offsets.push_back(int(start));
      if (node + 1 >= d.flat_node2pin_start.size()) {
        continue;
      }
      for (int j = d.flat_node2pin_start[node]; j < d.flat_node2pin_start[node + 1]; ++j) {
        const int pin = d.flat_node2pin[j], net = d.pin2net[pin], source = drivers[net];
        if (source >= 0 && source != pin && d.pin2node[source] != int(node)) {
          scene->fanin_nodes.push_back(d.pin2node[source]);
        }
      }
      auto first = scene->fanin_nodes.begin() + start;
      std::sort(first, scene->fanin_nodes.end());
      scene->fanin_nodes.erase(std::unique(first, scene->fanin_nodes.end()), scene->fanin_nodes.end());
    }
    scene->fanin_offsets.push_back(int(scene->fanin_nodes.size()));
  }
  scene->build_index();
  if (options.has_physical_clock_tree()) {
    // The native clock tree, by solver node: each physical clock net's driver (its first pin) and loads. The session
    // may be another process, so this is data in the scene; the handoff adds its estimates when it is on disk.
    for (size_t net = 0; net < v.ignored.clock_nets.size() && net + 1 < d.flat_net2pin_start.size(); ++net) {
      const int begin = d.flat_net2pin_start[net], end = d.flat_net2pin_start[net + 1];
      if (!v.ignored.clock_nets[net] || end - begin < 2) {
        continue;
      }
      const auto node_of = [&](int k) {
        const int node = d.pin2node[d.flat_net2pin[k]];
        return node >= 0 && size_t(node) < scene->nodes.size() ? node : -1;
      };
      gui::Clock_net clock;
      clock.driver = node_of(begin);
      // The driver names the net: net names change through legalization, the driver pin does not.
      clock.name = clock.driver >= 0 ? scene->nodes[size_t(clock.driver)].name : std::format("net#{}", net);
      for (int k = begin + 1; k < end; ++k) {
        clock.sinks.push_back(node_of(k));
      }
      scene->clock_nets.push_back(std::move(clock));
    }
    // A stage that writes next to the handoff (clock_initial, final, regions, ...) reads its parent's.
    auto directory = std::filesystem::path(options.output_dir);
    for (int up = 0; up < 3 && !directory.empty(); ++up, directory = directory.parent_path()) {
      const auto path = directory / "pcrs_clock.json";
      if (const auto handoff = file_utils::read_file(path.string())) {
        gui::annotate_clock(*scene, *handoff, path.string());
        break;
      }
    }
  }
  {
    // What the flow demands of a FIXED macro, as data (the flow and the session may be different processes): a pose the
    // agent or the page pins is held exactly through legalization, so one that misses the tracks ends the run later
    // ("fixed macro pin misses routing tracks"). One lattice per master and orientation the macro may take.
    std::set<std::pair<std::string, std::string>> done;
    for (size_t i = 0; i < scene->nodes.size() && i < v.cells.size(); ++i) {
      const auto& n = scene->nodes[i];
      if ((n.kind != gui::Kind::macro && n.kind != gui::Kind::fixed) || n.exclusion) {
        continue;
      }
      std::vector<std::string> orients{n.orient};
      orients.insert(orients.end(), n.allowed_orientations.begin(), n.allowed_orientations.end());
      for (const auto& orient : orients) {
        if (!done.emplace(n.master, orient).second) {
          continue;
        }
        const auto lattice = macro_track_lattice(tech, v.fp, n.master, ph::parse_orientation(orient));
        if (!lattice) {
          continue;
        }
        gui::Macro_tracks tracks;
        tracks.orient = orient;
        tracks.period_x = lattice->period[0];
        tracks.period_y = lattice->period[1];
        tracks.phases_x = lattice->phases[0];
        tracks.phases_y = lattice->phases[1];
        tracks.pins = lattice->pins;
        scene->track_lattices[n.master].push_back(std::move(tracks));
      }
    }
  }
  return scene;
}
}  // namespace place_impl
namespace {
// Edits from the session -> what the solver applies (pins, releases, centroid targets).
dp::InteractUpdate gui_update(const gui::Edits& edits) {
  dp::InteractUpdate update;
  for (const auto& p : edits.moves) {
    update.moves.push_back({p.node, p.x, p.y, 0});
  }
  for (const auto& p : edits.pins) {
    update.pins.push_back({p.node, p.x, p.y, 0});
  }
  update.releases = edits.releases;
  for (const auto& c : edits.centroids) {
    update.centroid_targets.push_back({c.group, c.x, c.y});
  }
  update.release_centroids = edits.release_centroids;
  for (const auto& p : edits.fixed_moves) {
    update.fixed_moves.push_back({p.node, p.x, p.y, 0});
  }
  return update;
}
}  // namespace
namespace place_impl {
double gui_hpwl_um(const dp::Design& d, const double* x, const double* y, double dbu) {
  const auto span = placed_wire_span(d, x, y);
  return (span[0] + span[1]) / dbu;
}
}  // namespace place_impl
namespace {
// Only numeric placement inputs and pin labels enter the single-threaded owner.
template <class Archive>
void frozen_map_fields(Archive& a, dp::Design& d, Gui_map_env& e, std::vector<std::tuple<std::string, double, double>>& ios) {
  auto& r = e.region;
  gui::wire::fields(a, d, e.bins, e.dbu, e.ch, e.cv, e.degree, e.accuracy, r.max_cells, r.merge_um, r.cut, r.h_tracks_per_um, r.v_tracks_per_um,
                    e.region_macros, ios);
}
// The region mesh at the given positions (what bus order and boundary pins are cut along in the detail-final phase) and
// where the nets cross its borders: each net's Steiner tree against every mesh edge. The crossings are the places the
// boundary pins of the region refinement would sit; the list is thinned to a cap, the total is reported.
gui::Grid gui_regions(const dp::Design& base, const double* x, const double* y, size_t n, const Gui_map_env& env) {
  gui::Grid g;
  dp::Design d = base;
  for (size_t i = 0; i < n && i < d.node_x.size(); ++i) {
    d.node_x[i] = x[i];
    d.node_y[i] = y[i];
  }
  for (int i = 0; i < d.num_movable; ++i) {
    if (!d.node_macro.empty() && d.node_macro[size_t(i)]) {
      g.note = "regions are cut around placed macros: they appear in the final phase";
      return g;
    }
  }
  const auto mesh = Region_mesh::build(d, env.region_macros, env.region_ios, env.region, env.dbu);
  for (const auto& r : mesh.rects) {
    g.rects.insert(g.rects.end(), {float(r.xl), float(r.yl), float(r.xh), float(r.yh), float(r.cells)});
  }
  if (mesh.rects.size() < 2) {
    g.note
        = std::format("one region: {} cells fit region.max_cells={}; lower synth.place.region.max_cells to partition it", d.num_movable, env.region.max_cells);
    return g;
  }
  constexpr size_t cap = 40000;
  size_t stride = 1, seen = 0, skipped = 0;
  const auto keep = [&](double cx, double cy, int axis) {
    ++g.crossing_total;
    if (seen++ % stride == 0) {
      g.crossings.insert(g.crossings.end(), {float(cx), float(cy), float(axis)});
      if (g.crossings.size() > 3 * cap) {  // thin to every other one
        std::vector<float> half;
        for (size_t i = 0; i + 2 < g.crossings.size(); i += 6) {
          half.insert(half.end(), g.crossings.begin() + long(i), g.crossings.begin() + long(i) + 3);
        }
        g.crossings = std::move(half);
        stride *= 2;
      }
    }
  };
  std::vector<Point> points;
  for (size_t net = 0; net + 1 < d.flat_net2pin_start.size(); ++net) {
    const int begin = d.flat_net2pin_start[net], end = d.flat_net2pin_start[net + 1];
    if (end - begin < 2) {
      continue;
    }
    if (end - begin > 64) {  // a wide net (clock, reset): its tree is not the story
      ++skipped;
      continue;
    }
    points.clear();
    int first = -2;
    bool crosses = false;
    for (int k = begin; k < end; ++k) {
      const int p = d.flat_net2pin[size_t(k)], node = d.pin2node[size_t(p)];
      const double px = d.node_x[size_t(node)] + d.pin_offset_x[size_t(p)], py = d.node_y[size_t(node)] + d.pin_offset_y[size_t(p)];
      points.emplace_back(px, py);
      const int at = mesh.rect_of(px, py).value_or(-1);
      if (first == -2) {
        first = at;
      } else if (at != first) {
        crosses = true;
      }
    }
    if (!crosses) {
      continue;
    }
    const auto tree = steiner_tree(points);
    for (const auto& [a, b] : tree.edges) {
      const auto [ax, ay] = tree.points[a];
      const auto [bx, by] = tree.points[b];
      for (const auto& e : mesh.edges) {
        const double pa = e.axis == 0 ? ax : ay, pb = e.axis == 0 ? bx : by;
        if ((pa < e.position) == (pb < e.position) || pa == pb) {
          continue;
        }
        const double t = (e.position - pa) / (pb - pa);
        const double along = e.axis == 0 ? ay + t * (by - ay) : ax + t * (bx - ax);
        if (along < e.low || along > e.high) {
          continue;
        }
        e.axis == 0 ? keep(e.position, along, 0) : keep(along, e.position, 1);
      }
    }
  }
  g.note = std::format("{} regions, {} net crossings of their borders{}", mesh.rects.size(), g.crossing_total,
                       skipped ? std::format(" ({} wide nets left out)", skipped) : std::string{});
  return g;
}
}  // namespace
namespace place_impl {
// "rudy" (bounding-box demand) or "rsmt" (Steiner demand) utilization of the given positions: max of the two directions.
gui::Grid gui_map(const std::string& kind, const dp::Design& base, const double* x, const double* y, size_t n, const Gui_map_env& env) {
  if (kind == "regions") {
    return gui_regions(base, x, y, n, env);
  }
  dp::Design d = base;
  for (size_t i = 0; i < n && i < d.node_x.size(); ++i) {
    d.node_x[i] = x[i];
    d.node_y[i] = y[i];
  }
  dp::RudyOptions ro;
  ro.bins_x = ro.bins_y = env.bins;
  ro.horizontal_capacity = env.ch;
  ro.vertical_capacity = env.cv;
  ro.macro_blockages = ro.pin_access = true;
  ro.model = kind == "rsmt" ? dp::RudyModel::rsmt : dp::RudyModel::bbox;
  ro.degree = env.degree;
  ro.accuracy = env.accuracy;
  ro.initialize = env.init;
  const auto r = dp::rudy(d, ro);
  gui::Grid g;
  g.bx = g.by = env.bins;
  g.v.resize(r.horizontal.size());
  for (size_t i = 0; i < g.v.size(); ++i) {
    g.v[i] = float(std::max(r.horizontal[i], i < r.vertical.size() ? r.vertical[i] : 0.));
    g.peak = std::max(g.peak, double(g.v[i]));
  }
  g.overflow = r.overflow;
  return g;
}
}  // namespace place_impl
namespace {
// Each trial sees the same fully initialized timer. Only nets incident to
// a moved node acquire new RC. Include every load on a crossing net and
// propagate timing over the complete constrained design.
void gui_trial_timing(gui::Timing_query& query, timing::Whatif& journal, const View& view, dp::Design& design, const ph::Technology& tech,
                      const Options& options) {
  const auto wire = placement_wire_rc(view, design, tech, options);
  const auto original = journal.failing_endpoints(0);
  query.baseline_failing = original.size();
  const auto baseline_wns = journal.wns(), baseline_tns = journal.tns();
  query.wns_ps = baseline_wns;
  query.tns_ps = baseline_tns;
  const Geometry_view geometry{view, design};
  for (auto& trial : query.trials) {
    std::set<int> nets;
    std::vector<gui::Edit_pin> before;
    const auto mark = journal.mark();
    try {
      for (const auto& move : trial.moves) {
        const auto node = move.node;
        if (node < 0 || size_t(node) >= view.cells.size()) {
          throw std::invalid_argument("invalid physical node");
        }
        before.push_back({node, design.node_x[node], design.node_y[node]});
        design.node_x[node] = move.x;
        design.node_y[node] = move.y;
        for (int k = design.flat_node2pin_start.at(node); k < design.flat_node2pin_start.at(node + 1); ++k) {
          nets.insert(design.pin2net.at(design.flat_node2pin.at(k)));
        }
      }
      trial.touched = nets.size();
      if (nets.size() > trial.max_nets) {
        throw std::runtime_error("touched-net budget exceeded");
      }
      for (const int net : nets) {
        const int first = design.flat_net2pin_start.at(net), end = design.flat_net2pin_start.at(net + 1);
        if (end - first < 2) {
          continue;
        }
        std::vector<std::pair<std::string, std::pair<double, double>>> pins;
        pins.reserve(end - first);
        for (int pin = first; pin < end; ++pin) {
          pins.emplace_back(view.pins[pin].label(), geometry.pin_position(pin, geometry.pin_offset(pin)));
        }
        bool approximate = false;
        journal.set_net(
            steiner_rc(pins.front().first, pins, options.clock_tree && view.ignored.clock_nets.at(net) ? wire.clock : wire.signal, tech.dbu, &approximate));
      }
      trial.wns_ps = journal.wns();
      trial.tns_ps = journal.tns();
      trial.failing = journal.failing_endpoints(0).size();
    } catch (const std::exception& error) {
      trial.error = error.what();
    }
    for (auto it = before.rbegin(); it != before.rend(); ++it) {
      design.node_x[it->node] = it->x;
      design.node_y[it->node] = it->y;
    }
    journal.rollback(mark);
    if (journal.mark() != mark || journal.wns() != baseline_wns || journal.tns() != baseline_tns || journal.failing_endpoints(0) != original) {
      throw std::runtime_error("timing journal failed to restore its baseline");
    }
  }
  query.rollback_verified = true;
}
}  // namespace
namespace place_impl {
// WNS/TNS (ps) of the given positions through the flow's timer (Options::gui_rank), the way a GP checkpoint ranks them:
// RC from the geometry, then a ranking evaluation. It reads the solver and never feeds anything back.
bool gui_timing_feedback(const Timing_feedback& fb, gui::Timing_query& q, const Options& options) {
  if (q.full && fb.wns && options.gui && q.frame && options.gui_journal && *options.gui_journal) {
    if (auto scene = options.gui->scene()) {
      q.endpoints = gui::endpoint_evidence(*scene, *q.frame, **options.gui_journal);
    }
  }
  // The most critical cells: the worst pin slack of each instance (pin labels are "instance:pin"), ascending.
  const auto critical = [&] {
    if (!q.want_critical) {
      return;
    }
    std::unordered_map<std::string, double> worst;
    const auto record = [&](const Pin_label& label, double slack, bool clock) {
      if (clock || !std::isfinite(slack) || label.bare()) {
        return;
      }
      const double value = slack * fb.time_unit_ps;
      auto [it, inserted] = worst.emplace(label.instance().str(), value);
      if (!inserted) {
        it->second = std::min(it->second, value);
      }
    };
    if (fb.ranking() && fb.ranking()->layout) {
      const auto& rank = *fb.ranking();
      for (size_t i = 0; i < rank.values.size() && i < rank.layout->labels.size(); ++i) {
        record(rank.layout->labels[i], rank.values[i].slack, rank.values[i].clock);
      }
    } else {
      fb.for_each_pin([&](const auto& label, const auto& pin) {
        if (pin.slack) {
          record(label, *pin.slack, pin.clock);
        }
      });
    }
    std::vector<std::pair<std::string, double>> sorted(worst.begin(), worst.end());
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second != b.second ? a.second < b.second : a.first < b.first; });
    for (const auto& entry : sorted) {
      if (int(q.critical.size()) >= q.n || (q.margin_ps >= 0 && entry.second > sorted.front().second + q.margin_ps)) {
        break;
      }
      q.critical.push_back(entry);
    }
  };
  if (q.full) {
    q.path = fb.path;
    if (fb.hold_wns) {
      q.hold_wns_ps = *fb.hold_wns * fb.time_unit_ps;
    }
    if (fb.electrical_pin_feedback) {
      q.electrical_violations = int(fb.violations);
    }
  }
  if (fb.wns) {
    q.wns_ps = *fb.wns * fb.time_unit_ps;
    q.tns_ps = fb.tns ? *fb.tns * fb.time_unit_ps : std::nan("");
    critical();
    return true;
  }
  // A ranking evaluation has no sign-off WNS/TNS (and the shared detailed-evaluation allowance must not be spent here):
  // report the worst pin slack as an estimate and leave TNS unknown.
  if (!q.full && fb.ranking()) {
    double worst = std::numeric_limits<double>::infinity();
    for (const auto& pin : fb.ranking()->values) {
      if (!pin.clock && std::isfinite(pin.slack)) {
        worst = std::min(worst, pin.slack);
      }
    }
    if (std::isfinite(worst)) {
      q.wns_ps = worst * fb.time_unit_ps;
      q.tns_ps = std::nan("");
      critical();
      return true;
    }
  }
  return false;
}
}  // namespace place_impl
namespace {
bool gui_timing(const View& v, const ph::Technology& tech, const Options& options, const Result& result, const dp::Design& base, const double* x,
                const double* y, size_t n, gui::Timing_query& q, const Gui_map_env* env) {
  const auto& provider = q.full ? options.gui_evaluate : options.gui_rank;
  if (!provider || !result.graph) {
    return false;
  }
  dp::Design d = base;
  for (size_t i = 0; i < n && i < d.node_x.size(); ++i) {
    d.node_x[i] = x[i];
    d.node_y[i] = y[i];
  }
  const Geometry_view geometry{v, d};
  Scoped_poses restore;
  restore.poses.reserve(v.cells.size());
  for (size_t i = 0; i < v.cells.size(); ++i) {
    const auto node = v.cells[i].node;
    const auto attr = node.attr(attrs::place);
    restore.poses.emplace_back(node, attr.has() ? std::optional<Ann_place>(attr.get()) : std::nullopt);
    node.attr(attrs::place).set(geometry.pose(i));
  }
  Result checkpoint;
  checkpoint.prects = v.prects;
  checkpoint.graph = result.graph;
  checkpoint.net_weights = v.weights;
  checkpoint.fp_library = result.fp_library;
  const auto rc_start = std::chrono::steady_clock::now();
  checkpoint.parasitics = estimate_partial_rc(geometry, tech, options, nullptr, nullptr, nullptr, false);
  record_poses(*checkpoint.parasitics, geometry);
  const auto sta_start = std::chrono::steady_clock::now();
  q.rc_s = std::chrono::duration<double>(sta_start - rc_start).count();
  const auto fb = prects_data_timing(provider({checkpoint.graph, checkpoint.parasitics, v.ignored}), v.ignored);
  q.sta_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - sta_start).count();
  if (q.request_checkpoint && !env) {
    q.checkpoint_error = "this gate has no portable placement map provider";
  }
  if (q.request_checkpoint && env && options.gui_journal && *options.gui_journal && fb.wns && fb.tns) {
    auto timer = (*options.gui_journal)->frozen_checkpoint();
    if (!timer.empty()) {
      std::vector<std::string> labels, excluded(v.ignored.pins.begin(), v.ignored.pins.end());
      for (const auto& p : v.pins) {
        labels.push_back(p.label());
      }
      const auto wire = placement_wire_rc(v, d, tech, options);
      std::vector<std::tuple<std::string, double, double>> ios;
      for (const auto& io : env->region_ios) {
        ios.emplace_back(io.name, io.x, io.y);
      }
      gui::wire::Encoder a;
      binary_message::put(a, timer, labels, excluded, per_um(wire.signal), double(tech.dbu), *fb.wns, *fb.tns, options.density);
      auto settings = *env;
      frozen_map_fields(a, d, settings, ios);
      if (options.clock_tree) {
        std::vector<uint32_t> clocks;
        for (size_t net = 0; net < v.ignored.clock_nets.size(); ++net) {
          if (v.ignored.clock_nets[net]) {
            clocks.push_back(net);
          }
        }
        binary_message::put(a, per_um(wire.clock), clocks);
      }
      q.checkpoint = std::move(a.bytes);
      if (!q.native_endpoint.empty() && !gui::retain_native_gp(q.native_endpoint, q.frame->stats.optimizer_identity)) {
        q.native_endpoint.clear();
      }
    }
  }
  if (!q.trials.empty()) {
    if (!fb.wns || !options.gui_journal || !*options.gui_journal) {
      return false;
    }
    gui_trial_timing(q, **options.gui_journal, v, d, tech, options);
    return q.rollback_verified;
  }
  q.hpwl_um = gui_hpwl_um(d, d.node_x.data(), d.node_y.data(), tech.dbu);
  if (q.request_checkpoint && !q.want_critical && !q.checkpoint.empty()) {
    return true;
  }
  return gui_timing_feedback(fb, q, options);
}
}  // namespace
namespace place_impl {
gui::Timing_provider gui_timing_provider(const View* v, const ph::Technology* tech, const Options* options, const Result* result, const dp::Design* base,
                                         const double* x, const double* y, size_t n, const Gui_map_env* env) {
  return [=](gui::Timing_query& q) {
    return gui_timing(*v, *tech, *options, *result, *base, q.frame ? q.frame->x.data() : x, q.frame ? q.frame->y.data() : y, q.frame ? q.frame->x.size() : n, q,
                      env);
  };
}
}  // namespace place_impl
namespace {
gui::Fork_files gui_fork_build(const View& v, const ph::Technology& tech, const gui::Fork_request& req);
// Run the ordinary legalizer on an isolated placement. Rebuilding the arrays
// puts held and exterior cells in the fixed partition with their original pins.
// Coordinate descent on the exact weighted HPWL of incident nets. Each active
// pin's best interval is set by the other pins' extrema; all exterior pins are
// cached once. Row/site occupancy is checked by the same physical legalizer
// used for the full reference at the end of the bounded run.
int relax_scoped_cells(const dp::Design& design, const gui::Legalize_request& req, const std::vector<bool>& free, std::vector<double>& x,
                       std::vector<double>& y) {
  struct Extrema {
    double lo_x = std::numeric_limits<double>::infinity(), lo_y = lo_x, hi_x = -lo_x, hi_y = -lo_x;
    void add(double px, double py) {
      lo_x = std::min(lo_x, px);
      hi_x = std::max(hi_x, px);
      lo_y = std::min(lo_y, py);
      hi_y = std::max(hi_y, py);
    }
  };
  struct Incident {
    Extrema exterior;
    std::vector<int> active_pins;
    double weight = 1;
  };
  std::map<int, Incident> nets;
  std::vector<int> nodes;
  const auto movable = [&](int i) { return i >= 0 && i < design.num_movable && size_t(i) < free.size() && free[i]; };
  for (int i : req.active) {
    if (!movable(i)) {
      continue;
    }
    nodes.push_back(i);
    for (int j = design.flat_node2pin_start[i]; j < design.flat_node2pin_start[i + 1]; ++j) {
      const int net = design.pin2net[design.flat_node2pin[j]];
      auto [it, fresh] = nets.try_emplace(net);
      if (!fresh) {
        continue;
      }
      auto& touch = it->second;
      if (!design.net_weights.empty()) {
        touch.weight = design.net_weights[net];
      }
      for (int k = design.flat_net2pin_start[net]; k < design.flat_net2pin_start[net + 1]; ++k) {
        const int p = design.flat_net2pin[k], owner = design.pin2node[p];
        if (movable(owner)) {
          touch.active_pins.push_back(p);
        } else {
          touch.exterior.add(x[owner] + design.pin_offset_x[p], y[owner] + design.pin_offset_y[p]);
        }
      }
    }
  }
  std::ranges::sort(nodes);
  nodes.erase(std::unique(nodes.begin(), nodes.end()), nodes.end());
  if (nodes.empty()) {
    return 0;
  }
  const auto& die = design.layout;
  const gui::Box bounds = req.bounded_window ? req.window : gui::Box{die.xl, die.yl, die.xh, die.yh};
  auto best = [](std::vector<std::pair<double, double>>& ends, double old) {
    if (ends.empty()) {
      return old;
    }
    std::ranges::sort(ends);
    double half = 0;
    for (auto [v, w] : ends) {
      half += w / 2;
    }
    double sum = 0;
    for (size_t i = 0; i < ends.size(); ++i) {
      sum += ends[i].second;
      if (sum >= half) {
        return sum == half && i + 1 < ends.size() ? std::clamp(old, ends[i].first, ends[i + 1].first) : ends[i].first;
      }
    }
    return old;
  };
  for (int step = 0; step < req.iterations; ++step) {
    bool changed = false;
    for (int i : nodes) {
      std::map<int, Extrema> own;
      for (int j = design.flat_node2pin_start[i]; j < design.flat_node2pin_start[i + 1]; ++j) {
        const int p = design.flat_node2pin[j];
        own[design.pin2net[p]].add(design.pin_offset_x[p], design.pin_offset_y[p]);
      }
      std::vector<std::pair<double, double>> xends, yends;
      for (const auto& [net, offset] : own) {
        const auto& touch = nets.at(net);
        if (touch.weight <= 0) {
          continue;
        }
        auto ext = touch.exterior;
        for (int p : touch.active_pins) {
          const int owner = design.pin2node[p];
          if (owner != i) {
            ext.add(x[owner] + design.pin_offset_x[p], y[owner] + design.pin_offset_y[p]);
          }
        }
        if (!std::isfinite(ext.lo_x)) {
          continue;
        }
        xends.emplace_back(ext.lo_x - offset.lo_x, touch.weight);
        xends.emplace_back(ext.hi_x - offset.hi_x, touch.weight);
        yends.emplace_back(ext.lo_y - offset.lo_y, touch.weight);
        yends.emplace_back(ext.hi_y - offset.hi_y, touch.weight);
      }
      const double high_x = bounds.xh - design.node_size_x[i], high_y = bounds.yh - design.node_size_y[i];
      if (high_x < bounds.xl || high_y < bounds.yl) {
        throw std::runtime_error("cell does not fit movement window");
      }
      const double nx = std::clamp(std::round(best(xends, x[i])), bounds.xl, high_x), ny = std::clamp(std::round(best(yends, y[i])), bounds.yl, high_y);
      changed |= x[i] != nx || y[i] != ny;
      x[i] = nx;
      y[i] = ny;
    }
    if (!changed) {
      return step + 1;
    }
  }
  return req.iterations;
}
std::vector<Chunk_regions> gui_cell_regions(const View& view) {
  if (!view.partitioned()) {
    return {};
  }
  const auto& homes = *view.chunk_homes;
  const auto owners = chunk_membership(view, homes);
  std::vector<Chunk_regions> regions(owners.size());
  for (size_t i = 0; i < owners.size(); ++i) {
    if (!owners[i].empty()) {
      regions[i] = homes.regions.at(std::string(owners[i]));
    }
  }
  return regions;
}

std::string gui_chunk_error(const dp::Design& d, std::span<const Chunk_regions> regions) {
  for (size_t i = 0; i < regions.size(); ++i) {
    const double x = d.node_x.at(i), y = d.node_y.at(i);
    if (!chunk_contains(regions[i], {x, y, x + d.node_size_x.at(i), y + d.node_size_y.at(i)})) {
      return std::format("object {} extends outside its assigned chunk", i);
    }
  }
  return {};
}

// Both replay and snapshot use this numerical boundary. Every node, including
// pinless obstacles and IOs, stays in the design. The native solver accepts a
// movable prefix, so permute the nodes and every reference together.
gui::Legalize_result scoped_relax(const dp::Design& base, const gui::Legalize_request& req, double density, std::span<const Chunk_regions> regions) {
  const size_t n = base.node_x.size();
  if (req.x.size() != n || req.y.size() != n) {
    throw std::runtime_error("placement scope changed");
  }
  // With no movement scope the same native reference solve uses all movable objects.
  // The held set below still wins, including for a whole-design candidate.
  std::vector<bool> active(n, false);
  if (!req.scoped) {
    std::fill_n(active.begin(), base.num_movable, true);
  }
  for (auto i : req.active) {
    if (i >= 0 && i < base.num_movable) {
      active[i] = true;
    }
  }
  for (auto i : req.held) {
    active.at(i) = false;
  }
  std::vector<int> order(n), index(n);
  std::iota(order.begin(), order.end(), 0);
  const auto middle = std::stable_partition(order.begin(), order.end(), [&](int i) { return active[i]; });
  for (size_t i = 0; i < n; ++i) {
    index[order[i]] = i;
  }
  dp::Design local = base;
  local.num_movable = middle - order.begin();
  auto x = req.x, y = req.y;
  gui::Legalize_result result;
  if (req.bounded_window && req.scoped && !req.full_reference) {
    // Give legalization only sites in the requested window. Keep the parent
    // lattice origin when rounding the bounds, and retain every exterior node.
    auto& layout = local.layout;
    const auto align_up = [](double edge, double origin, double pitch) { return origin + std::ceil((edge - origin) / pitch) * pitch; };
    const auto align_down = [](double edge, double origin, double pitch) { return origin + std::floor((edge - origin) / pitch) * pitch; };
    layout.xh = std::min(layout.xh, align_down(req.window.xh, layout.xl, layout.site_width));
    layout.yh = std::min(layout.yh, align_down(req.window.yh, layout.yl, layout.row_height));
    layout.xl = std::max(layout.xl, align_up(req.window.xl, layout.xl, layout.site_width));
    layout.yl = std::max(layout.yl, align_up(req.window.yl, layout.yl, layout.row_height));
    for (auto i = order.begin(); i != middle; ++i) {
      if (base.node_size_x[*i] > layout.xh - layout.xl || base.node_size_y[*i] > layout.yh - layout.yl) {
        result.error = "active cell does not fit the placement sites in the movement window";
        return result;
      }
    }
  }
  if (req.scoped && !req.full_reference && req.iterations) {
    result.iterations = relax_scoped_cells(base, req, active, x, y);
  }
  local.node_x = std::move(x);
  local.node_y = std::move(y);
  const auto permute = [&](auto& values) {
    if (values.empty()) {
      return;
    }
    auto old = values;
    for (size_t i = 0; i < n; ++i) {
      values[i] = std::move(old[order[i]]);
    }
  };
  const auto permute_all = [&](auto&... fields) { (permute(fields), ...); };
  permute_all(local.node_x, local.node_y, local.node_size_x, local.node_size_y, local.node_macro, local.node_placement_mask, local.node_pad_x, local.node_pad_y,
              local.node_halo_x, local.node_halo_y, local.node_blocked_capacity_h, local.node_blocked_capacity_v, local.node_orientation,
              local.node_orientation_fixed, local.node_inflatable, local.node_legalize_fixed, local.node_legalize_last, local.node_legalize_weights,
              local.node_legalize_anchor_x, local.node_legalize_anchor_y, local.node_group_id, local.node_boxes, local.node_align_class, local.node_snap_class,
              local.node_centroid_color, local.centroid_node_area);
  for (auto& pin : local.pin2node) {
    pin = index.at(pin);
  }
  for (auto& edge : local.order_edges) {
    edge.from = index.at(edge.from);
    edge.to = index.at(edge.to);
  }
  for (auto& g : local.cohesion_groups) {
    for (auto& i : g.nodes) {
      i = index.at(i);
    }
  }
  for (auto& g : local.centroid_groups) {
    for (auto& i : g.nodes) {
      i = index.at(i);
    }
  }
  for (auto& r : local.density_reservations) {
    if (r.materialized_node >= 0) {
      r.materialized_node = index.at(r.materialized_node);
    }
  }
  local.build_maps();
  dp::Options options;
  options.target_density = density;
  options.num_threads = 1;
  options.max_iterations = (!req.scoped || req.full_reference) ? req.iterations : 0;
  options.min_slice_iterations = 0;
  options.add_fillers = false;
  options.legalize = true;
  options.detailed_place = false;
  if (local.num_movable) {
    require_single_row_cell_legalization(local);
    result.iterations += dreamplace(local, options).iterations;
  }
  auto verified = base;
  verified.node_x = req.x;
  verified.node_y = req.y;
  for (size_t i = 0; i < n; ++i) {
    const auto j = index[i];
    const auto nx = local.node_x[j], ny = local.node_y[j];
    if (!active[i]) {
      if (nx != req.x[i] || ny != req.y[i]) {
        result.error = "native legalizer displaced the frozen exterior";
        return result;
      }
      continue;
    }
    if (req.bounded_window
        && (nx < req.window.xl || ny < req.window.yl || nx + base.node_size_x[i] > req.window.xh || ny + base.node_size_y[i] > req.window.yh)) {
      result.error = "infeasible within movement window; expand scope explicitly";
      return result;
    }
    verified.node_x[i] = nx;
    verified.node_y[i] = ny;
    if (nx != req.x[i] || ny != req.y[i]) {
      result.moved.push_back({int(i), nx, ny});
    }
  }
  result.error = gui_chunk_error(verified, regions);
  if (!result.error.empty()) {
    result.moved.clear();
    return result;
  }
  std::string why;
  if (!dp::is_legal(verified, &why)) {
    result.error = "infeasible placement in requested scope: " + why;
    return result;
  }
  return result;
}
}  // namespace
namespace place_impl {
gui::Legalizer gui_legalizer(const View& view, const ph::Technology& tech, const Options& options) {
  return [&](const gui::Legalize_request& req) {
    gui::Legalize_result result;
    if (req.x.size() != view.design.node_x.size() || req.y.size() != req.x.size()) {
      throw std::runtime_error("legalizer scene changed");
    }
    if (req.scoped || req.iterations > 0) {
      return scoped_relax(view.design, req, options.density, gui_cell_regions(view));
    }
    View local = view;
    std::vector<bool> free(view.cells.size(), true);
    for (int index : req.held) {
      if (index >= 0 && size_t(index) < free.size()) {
        free[index] = false;
      }
    }
    auto x = req.x, y = req.y;
    for (size_t i = 0; i < local.cells.size(); ++i) {
      auto& cell = local.cells[i];
      cell.place.x = std::llround(x[i]);
      cell.place.y = std::llround(y[i]);
      cell.locked |= !free[i];
    }
    make_arrays(local, tech);
    dp::Options control;
    control.num_threads = options.threads;
    control.seed = options.seed;
    control.target_density = options.density;
    control.max_iterations = req.iterations;
    control.min_slice_iterations = 0;
    control.add_fillers = false;
    control.legalize = true;
    control.detailed_place = false;
    if (local.design.num_movable) {
      require_single_row_cell_legalization(local.design);
      result.iterations += dreamplace(local.design, control).iterations;
    }
    capture(local, tech, true);
    // Verify against the full design, including pinned and frozen cells.
    auto physical = view.design;
    for (size_t i = 0; i < view.cells.size(); ++i) {
      const auto& pose = local.cells.at(local.cell.at(view.cells[i].name)).place;
      physical.node_x[i] = pose.x;
      physical.node_y[i] = pose.y;
      if (req.bounded_window && free[i]
          && (pose.x < req.window.xl || pose.y < req.window.yl || pose.x + physical.node_size_x[i] > req.window.xh
              || pose.y + physical.node_size_y[i] > req.window.yh)) {
        result.error = "infeasible within movement window at " + std::string(view.cells[i].name.str()) + "; expand scope explicitly";
        return result;
      }
      if (pose.x != std::llround(req.x[i]) || pose.y != std::llround(req.y[i])) {
        if (!free[i] || int(i) >= view.design.num_movable) {
          result.error = "legalizer displaced a held object";
          return result;
        }
        result.moved.push_back({int(i), double(pose.x), double(pose.y)});
      }
    }
    result.error = gui_chunk_error(physical, gui_cell_regions(view));
    if (!result.error.empty()) {
      result.moved.clear();
      return result;
    }
    std::string why;
    if (!dp::is_legal(physical, &why)) {
      result.error = "infeasible placement in requested scope: " + why;
      return result;
    }
    return result;
  };
}
// The bounding box (DBU) of the accepted home regions of a chunk member; none when it has no home.
std::optional<std::array<double, 4>> chunk_bounds(const Clock_chunk_homes& homes, bool macro, std::string_view key) {
  const auto home = homes.member(macro, key);
  if (home.empty()) {
    return std::nullopt;
  }
  const auto it = homes.regions.find(std::string(home));
  if (it == homes.regions.end() || it->second.empty()) {
    return std::nullopt;
  }
  std::array<double, 4> b{std::numeric_limits<double>::max(), std::numeric_limits<double>::max(), std::numeric_limits<double>::lowest(),
                          std::numeric_limits<double>::lowest()};
  for (const auto& r : it->second) {
    b = {std::min(b[0], r[0]), std::min(b[1], r[1]), std::max(b[2], r[2]), std::max(b[3], r[3])};
  }
  return b;
}
}  // namespace place_impl
namespace {
// The GP origin box (lower-left corners) of node i whose body must stay inside `area` (DBU), within the core.
static std::optional<dp::PositionBox> origin_box(const dp::Design& d, size_t i, const std::array<double, 4>& area) {
  const auto& l = d.layout;
  // The body must fit the home and the padded body must fit the core.
  // Apply both tests before picking a window of a stepped home.
  const bool movable = i < static_cast<size_t>(d.num_movable);
  const double hx = movable && !d.node_halo_x.empty() ? d.node_halo_x[i] : 0;
  const double hy = movable && !d.node_halo_y.empty() ? d.node_halo_y[i] : 0;
  const dp::PositionBox b{std::max(l.xl + hx, area[0]), std::max(l.yl + hy, area[1]), std::min(l.xh - hx, area[2]) - d.node_size_x[i],
                          std::min(l.yh - hy, area[3]) - d.node_size_y[i]};
  if (b.xh < b.xl || b.yh < b.yl) {
    return std::nullopt;
  }
  return b;
}
// GP represents each cell with a single box of lower-left origins. On
// stepped homes use a maximal inscribed rectangle nearest the requested pose.
static std::optional<dp::PositionBox> nearest_origin(const View& v, const Clock_chunk_homes& homes, size_t i, std::string_view home, double x, double y,
                                                     double& best) {
  const auto& regions = homes.regions.at(std::string(home));
  Chunk_regions windows = regions;
  std::vector<Chunk_box> scratch;
  if (regions.size() > 1) {
    if (&homes == v.chunk_homes.get()) {
      windows = v.home_windows.at(std::string(home));
    } else {
      scratch = chunk_windows(regions);
      windows = scratch;
    }
  }
  std::optional<dp::PositionBox> fence;
  for (const auto& area : windows) {
    if (const auto box = origin_box(v.design, i, area)) {
      const double distance = std::abs(x - std::clamp(x, box->xl, box->xh)) + std::abs(y - std::clamp(y, box->yl, box->yh));
      if (distance < best) {
        best = distance;
        fence = box;
      }
    }
  }
  return fence;
}
}  // namespace
namespace place_impl {
std::vector<Chunk_box> chunk_windows(Chunk_regions regions) {
  if (regions.size() <= 1) {
    return std::vector<Chunk_box>(regions.begin(), regions.end());
  }
  std::vector<Chunk_box> windows;
  for (const auto& b : inscribed_rectangles(regions)) {
    windows.push_back({b.xl, b.yl, b.xh, b.yh});
  }
  return windows;
}

void View::set_chunk_plan(std::shared_ptr<const std::string> plan) {
  chunk_plan = std::move(plan);
  chunk_homes = chunk_plan ? std::make_shared<const Clock_chunk_homes>(chunk_plan) : nullptr;
  home_windows.clear();
  inferred_chunk_owners.clear();
  if (partitioned()) {
    for (const auto& [home, regions] : chunk_homes->regions) {
      home_windows.emplace(home, chunk_windows(regions));
    }
  }
}

static std::vector<std::string_view> resolve_chunk_membership(const View& v, const Clock_chunk_homes& homes, absl::flat_hash_map<Name, std::string>* inferred) {
  const auto& d = v.design;
  std::vector<std::string_view> owner(v.cells.size());
  if (homes.regions.empty()) {
    return owner;
  }
  // Match the original fp_plan color projection. Interning by spelling also
  // avoids normalizing the same hierarchical name for each cell in a color.
  absl::flat_hash_map<std::string_view, std::string_view> colors;
  const auto color_home = [&](std::string_view key) {
    auto [it, fresh] = colors.try_emplace(key);
    if (fresh) {
      it->second = homes.member(false, key);
    }
    return it->second;
  };
  std::vector<size_t> unassigned;
  std::vector<bool> uncolored(v.cells.size());
  for (size_t i = 0; i < v.cells.size(); ++i) {
    if (d.placement_mask(i) != dp::PlacementMask::none) {
      continue;
    }
    const auto& c = v.cells[i];
    if (i < d.node_macro.size() && d.node_macro[i]) {
      if (homes.obstacles.contains(c.name.view())) {
        continue;  // It was there before the walls. It keeps to no home and gives none to its neighbors.
      }
      owner[i] = homes.member(true, c.name.view());
    } else {
      if (!c.node.is_invalid() && gu::Color_group::has(c.node)) {
        owner[i] = color_home(gu::Color_group::text(c.node));
      }
      if (owner[i].empty() && !generated_tie(c.name.view())) {
        owner[i] = color_home(c.block.view());
      }
    }
    if (owner[i].empty() && &homes == v.chunk_homes.get()) {
      if (const auto it = v.inferred_chunk_owners.find(c.name); it != v.inferred_chunk_owners.end()) {
        if (!it->second.empty()) {
          owner[i] = homes.regions.find(it->second)->first;
        }
        continue;
      }
    }
    if (owner[i].empty()) {
      unassigned.push_back(i);
      uncolored[i] = true;
    }
  }
  // Cells that were inserted after the cut (buffers, the clock tree) may have no color, and the group of the generated ties
  // is only an area. Those connected to each other form a group here. It belongs to the home of the cells around it. When
  // they are in several homes, or one of them is in none (a port, a macro that was there before the walls), the group
  // belongs to none either: it carries wires across a wall. The answer does not depend on the current GP iterate.
  std::vector<bool> wiring(v.cells.size());
  if (!unassigned.empty() && d.flat_node2pin_start.size() > v.cells.size() && !d.flat_net2pin_start.empty()) {
    std::vector<bool> visited(d.flat_net2pin_start.size() - 1), grouped(v.cells.size());
    for (const size_t first : unassigned) {
      if (grouped[first]) {
        continue;
      }
      std::vector<size_t> group{first};
      std::string_view home;
      bool outside = false;
      grouped[first] = true;
      for (size_t k = 0; k < group.size(); ++k) {
        for (int p = d.flat_node2pin_start[group[k]]; p < d.flat_node2pin_start[group[k] + 1]; ++p) {
          const int n = d.pin2net[d.flat_node2pin[p]];
          if (visited[n] || (!d.net_mask.empty() && !d.net_mask[n])) {
            continue;
          }
          visited[n] = true;
          for (int q = d.flat_net2pin_start[n]; q < d.flat_net2pin_start[n + 1]; ++q) {
            const auto j = size_t(d.pin2node[d.flat_net2pin[q]]);
            if (j >= owner.size() || (owner[j].empty() && !uncolored[j])) {
              outside = true;
            } else if (!owner[j].empty()) {
              outside |= !home.empty() && home != owner[j];
              home = owner[j];
            } else if (!grouped[j]) {
              grouped[j] = true;
              group.push_back(j);
            }
          }
        }
      }
      for (const size_t i : group) {
        owner[i] = outside ? std::string_view{} : home;
        wiring[i] = outside;
      }
    }
  }
  for (const size_t i : unassigned) {
    if (owner[i].empty() && !wiring[i]) {
      // Disconnected cells need a home that can accommodate the entire body.
      double best = INFINITY;
      for (const auto& [home, regions] : homes.regions) {
        if (nearest_origin(v, homes, i, home, d.node_x[i], d.node_y[i], best)) {
          owner[i] = home;
        }
      }
      if (owner[i].empty()) {
        throw std::runtime_error("no chunk can contain the footprint of " + v.cells[i].name);
      }
    }
    if (inferred) {
      inferred->try_emplace(v.cells[i].name, owner[i]);
    }
  }
  return owner;
}

std::vector<std::string_view> chunk_membership(const View& v, const Clock_chunk_homes& homes) {
  return resolve_chunk_membership(v, homes, nullptr);
}

std::vector<std::string_view> chunk_membership(View& v, const Clock_chunk_homes& homes) {
  // On the first array bind, record inferred owners by stable instance name.
  // Later binds may reorder cells and neither a drag nor an ECO may re-home them.
  return resolve_chunk_membership(v, homes, &homes == v.chunk_homes.get() ? &v.inferred_chunk_owners : nullptr);
}

std::vector<Chunk_regions> chunk_regions(const View& v, const Clock_chunk_homes& homes, const ph::Floorplan& frame) {
  std::vector<Chunk_regions> regions(frame.components.size());
  const auto owner = chunk_membership(v, homes);
  // The cell array is reordered after each rebind. A legalization frame may
  // also contain physical-only taps and masks in addition to the logical cells.
  for (size_t i = 0; i < frame.components.size(); ++i) {
    const auto& c = frame.components[i];
    const auto it = v.cell.find(c.name);
    if (it != v.cell.end() && !owner[it->second].empty()) {
      regions[i] = homes.regions.at(std::string(owner[it->second]));
    }
  }
  return regions;
}

std::optional<dp::PositionBox> chunk_fence_box(const View& v, const Clock_chunk_homes& homes, size_t i, std::string_view home) {
  if (homes.regions.size() < 2 || i >= v.cells.size()) {
    return std::nullopt;
  }
  if (home.empty()) {
    home = chunk_membership(v, homes)[i];
  }
  if (home.empty()) {
    return std::nullopt;
  }
  double best = INFINITY;
  const auto fence = nearest_origin(v, homes, i, home, v.design.node_x[i], v.design.node_y[i], best);
  if (!fence) {
    throw std::runtime_error(std::format("chunk {} cannot contain the footprint of {}", home, v.cells[i].name.view()));
  }
  return fence;
}
}  // namespace place_impl
namespace {
// A drag can switch GP windows within a stepped home. Keep the accepted
// ownership and project a drop outside that home to the nearest valid origin.
static std::vector<dp::NodeBoxUpdate> gui_fence_edits(gui::Edits& edits, View& v, gui::Session& session) {
  std::vector<dp::NodeBoxUpdate> boxes;
  if (!v.partitioned() || (edits.moves.empty() && edits.pins.empty())) {
    return boxes;
  }
  const auto& homes = *v.chunk_homes;
  const auto owner = chunk_membership(v, homes);
  auto& d = v.design;
  for (auto* list : {&edits.moves, &edits.pins}) {
    for (auto& m : *list) {
      const auto i = size_t(m.node);
      if (m.node < 0 || m.node >= d.num_movable || i >= owner.size() || owner[i].empty()) {
        continue;
      }
      double best = INFINITY;
      const auto box = nearest_origin(v, homes, i, owner[i], m.x, m.y, best);
      if (!box) {
        throw std::runtime_error(std::format("chunk {} cannot contain the footprint of {}", owner[i], v.cells[i].name.view()));
      }
      if (best > 0) {
        m.x = std::clamp(m.x, box->xl, box->xh);
        m.y = std::clamp(m.y, box->yl, box->yh);
        session.set_note(std::format("kept {} inside chunk {}", v.cells[i].name.view(), owner[i]));
      }
      if (i < d.node_boxes.size()) {
        d.node_boxes[i] = *box;
      }
      boxes.push_back({m.node, *box});
    }
  }
  return boxes;
}
// Fixed macros the user moved while the macro or final GP runs (gui::Edits::fixed_moves). Each goes to the legal spot
// nearest to the drop and stays FIXED there: the placement's own record of it follows, and the edit is rewritten to
// that spot for the solver, which keeps the cells where they are and goes on around it. A move with no legal spot, or
// of a node the solver holds for another reason, is dropped with a note. `physical` is the design a solver is about to
// start from (a move made at the gate before it).
void gui_fixed_macro_moves(gui::Edits& edits, View& v, const ph::Technology& tech, const dp::Design& design, gui::Session& session,
                           dp::Design* physical = nullptr) {
  if (edits.fixed_moves.empty()) {
    return;
  }
  const bool complete = std::ranges::none_of(
      v.cells, [&](const auto& c) { return c.place.status != Status::FIXED && c.place.status != Status::LOCKED && ph::hard_macro(tech.macros.at(c.macro)); });
  const auto owner = v.partitioned() ? chunk_membership(v, *v.chunk_homes) : std::vector<std::string_view>{};
  std::vector<gui::Edit_pin> kept;
  for (auto move : edits.fixed_moves) {
    const auto i = size_t(std::max(0, move.node));
    if (move.node < design.num_movable || i >= v.cells.size() || i >= design.node_macro.size() || !design.node_macro[i]
        || design.placement_mask(i) != dp::PlacementMask::none || v.cells[i].place.status != Status::FIXED) {
      session.set_note("macro move refused: the placer holds this object where it is");
      continue;
    }
    std::string why;
    const auto* windows = owner.empty() || owner[i].empty() ? nullptr : &v.home_windows.at(std::string(owner[i]));
    const auto pose = nearest_legal_macro_pose(v, tech, design, i, move.x, move.y, v.halo_x, v.halo_y, placed_keepouts(v, i), complete, why, windows);
    if (!pose) {
      session.set_note("macro move refused for " + v.cells[i].name.str() + ": " + why);
      continue;
    }
    v.cells[i].place.x = pose->first;
    v.cells[i].place.y = pose->second;
    move.x = double(pose->first);
    move.y = double(pose->second);
    if (physical) {
      physical->node_x.at(i) = move.x;
      physical->node_y.at(i) = move.y;
    }
    kept.push_back(move);
  }
  edits.fixed_moves = std::move(kept);
}
// Movable macros the user holds (pins) reach the legalizer as obstacles at the held origin, and a drop is wherever the
// mouse stopped: between sites, off the routing tracks, over the core edge or another macro. Each goes to the legal
// origin nearest to its drop first, in the order given (an earlier one is an obstacle of the later ones), and is held
// there. One with no legal origin is not held: the legalizer places it like any other macro. Never an error: a wrong
// move must not end the run.
template <class Pins>
void gui_legal_macro_holds(dp::Design& physical, Pins& pins, const View& v, const ph::Technology& tech, gui::Session* session) {
  if (pins.empty()) {
    return;
  }
  const auto owner = v.partitioned() ? chunk_membership(v, *v.chunk_homes) : std::vector<std::string_view>{};
  std::vector<Macro_keepout> held;
  const int64_t hx = std::max(v.halo_x, v.plan_pad_x), hy = std::max(v.halo_y, v.plan_pad_y);  // as align_macro_geometry
  std::erase_if(pins, [&](auto& p) {
    const auto i = size_t(std::max(0, p.node));
    if (p.node < 0 || p.node >= physical.num_movable || i >= v.cells.size() || physical.node_macro.empty() || !physical.node_macro[i]
        || physical.placement_mask(i) != dp::PlacementMask::none || ph::soft_block(tech.macros.at(v.cells[i].macro))) {
      return false;  // a cell, or a block the row rules do not bind
    }
    auto keep = placed_keepouts(v, i);
    keep.insert(keep.end(), held.begin(), held.end());
    std::string why;
    const auto* windows = owner.empty() || owner[i].empty() ? nullptr : &v.home_windows.at(std::string(owner[i]));
    const auto pose = nearest_legal_macro_pose(v, tech, physical, i, p.x, p.y, hx, hy, keep, false, why, windows);
    if (!pose) {
      if (session) {
        session->set_note(v.cells[i].name.str() + " is not held where it was put (" + why + "): the legalizer places it");
      }
      return true;
    }
    p.x = double(pose->first);
    p.y = double(pose->second);
    physical.node_x.at(i) = p.x;
    physical.node_y.at(i) = p.y;
    held.push_back({i, pose->first, pose->second});
    return false;
  });
}
}  // namespace
namespace place_impl {
void gui_apply_positions(dp::Design& physical, const gui::Edits& edits) {
  for (const auto* updates : {&edits.moves, &edits.pins}) {
    for (const auto& move : *updates) {
      if (move.node >= 0 && move.node < physical.num_movable) {
        auto x = move.x, y = move.y;
        if (!physical.node_boxes.empty()) {
          const auto& box = physical.node_boxes.at(move.node);
          x = std::clamp(x, box.xl, box.xh);
          y = std::clamp(y, box.yl, box.yh);
        }
        physical.node_x.at(move.node) = x;
        physical.node_y.at(move.node) = y;
      }
    }
  }
}
// Publishes this phase, blocks at its gate (the session starts paused), and installs the poll hook and the
// legalization gate on `control`. Pins that survived from an earlier phase move the design before the solve.
std::shared_ptr<Gui_map_env> gui_map_environment(const View& v, const ph::Technology& tech, const Options& options, const dp::Options& control) {
  const auto& d = v.design;
  auto env = std::make_shared<Gui_map_env>();
  env->ch = control.route_capacity_h;
  env->cv = control.route_capacity_v;
  env->init = control.route_initialize;
  env->bins = std::clamp(route_grid_bins(control.auxiliary_bins, options.bins), 8, 64);
  env->degree = control.route.degree;
  env->accuracy = control.route.accuracy;
  env->dbu = tech.dbu;
  env->region = region_options_with_tracks(tech, v.fp, options.region, options.legroute_options.route_layers);
  for (size_t i = size_t(std::max(0, d.num_movable)); i < v.cells.size(); ++i) {  // the fixed macros (not placement masks)
    if (!tech.macros.at(v.cells[i].macro).klass.starts_with("CORE") && !v.cells[i].name.starts_with("__lhd_frame_mask_")) {
      env->region_macros.push_back(int(i));
    }
  }
  for (const auto& t : v.fp.terminals) {
    env->region_ios.push_back({t.name, double(t.x), double(t.y)});
  }
  return env;
}
}  // namespace place_impl
namespace {
// Growth uses the free space to the right of an active cell at its submitted pose. Keep all
// pre-existing footprints, including other active cells, as obstacles. A shared row band is
// conservative at an overlapping GP gate. Overlapping cells may still choose a smaller drive.
std::map<std::string, double> scoped_sizing_widths(const View& v, const gui::Repair_scope& scope) {
  const auto& d = v.design;
  const auto owner = v.partitioned() ? chunk_membership(v, *v.chunk_homes) : std::vector<std::string_view>{};
  std::map<int, double> limits;
  for (const auto& name : scope.nodes) {
    const int i = v.cell.at(name);
    if (i >= d.num_movable) {
      throw std::invalid_argument("repair scope member is fixed: " + name);
    }
    double right = d.layout.xh;
    if (scope.window) {
      const auto& b = *scope.window;
      if (d.node_x[i] < b.xl || d.node_x[i] + d.node_size_x[i] > b.xh || d.node_y[i] < b.yl || d.node_y[i] + d.node_size_y[i] > b.yh) {
        throw std::invalid_argument("patched cell exceeds repair window: " + name);
      }
      right = std::min(right, b.xh);
    }
    if (!owner.empty() && !owner[i].empty()) {
      double edge = d.node_x[i];
      for (const auto& b : v.home_windows.at(std::string(owner[i]))) {
        if (d.node_x[i] >= b[0] && d.node_y[i] >= b[1] && d.node_y[i] + d.node_size_y[i] <= b[3]) {
          edge = std::max(edge, b[2]);
        }
      }
      if (edge < d.node_x[i] + d.node_size_x[i]) {
        throw std::invalid_argument("patched cell exceeds assigned chunk: " + name);
      }
      right = std::min(right, edge);
    }
    limits[i] = right - d.node_x[i];
  }
  struct Span {
    double left, right;
    int node;
  };
  std::map<int, std::vector<Span>> rows;
  for (size_t i = 0; i < v.terminal_begin; ++i) {
    if (d.node_size_x[i] <= 0 || d.node_size_y[i] <= 0) {
      continue;
    }
    const double hx = d.node_halo_x.empty() ? 0 : d.node_halo_x[i];
    const double hy = d.node_halo_y.empty() ? 0 : d.node_halo_y[i];
    const int first = std::floor((d.node_y[i] - hy - d.layout.yl) / d.layout.row_height);
    const int end = std::ceil((d.node_y[i] + d.node_size_y[i] + hy - d.layout.yl) / d.layout.row_height);
    for (int row = first; row < end; ++row) {
      rows[row].push_back({d.node_x[i] - hx, d.node_x[i] + d.node_size_x[i] + hx, int(i)});
    }
  }
  for (auto& [row, spans] : rows) {
    std::ranges::sort(spans, {}, &Span::left);
    double previous = -std::numeric_limits<double>::infinity();
    for (size_t k = 0; k < spans.size(); ++k) {
      const auto& span = spans[k];
      if (auto it = limits.find(span.node); it != limits.end()) {
        double width = it->second;
        if (k + 1 < spans.size()) {
          width = std::min(width, spans[k + 1].left - span.left);
        }
        if (previous > span.left) {
          width = 0;
        }
        it->second = std::max(d.node_size_x[span.node], width);
      }
      previous = std::max(previous, span.right);
    }
  }
  std::map<std::string, double> widths;
  for (const auto& [i, limit] : limits) {
    widths.emplace(v.cells[i].name, limit);
  }
  return widths;
}
}  // namespace
namespace place_impl {
void gui_scoped_repair(const gui::Edits& edits, const View& baseline, const dp::Design& physical, const ph::Technology& tech, const Options& options,
                       const Result& source, const Gui_map_env& env) {
  if (!edits.repair) {
    return;
  }
  const auto& scope = *edits.repair;
  auto session = options.gui;
  if (!session->config().scoped_repair_worker || !options.gui_evaluate || !source.graph || scope.x.size() != physical.node_x.size()
      || scope.y.size() != scope.x.size()) {
    throw std::runtime_error("scoped repair has no matching timing/physical baseline");
  }
  // This is a terminal private replay. Clone the graph and keep the solver's exact arrays,
  // ordering and frozen exterior. Only pin offsets and timing loads of resized gates change.
  Result state;
  state.fp_library = std::make_shared<hhds::GraphLibrary>();
  state.graph = copy_with_callees(*state.fp_library, *source.graph);
  if (!state.graph) {
    throw std::runtime_error("could not clone the scoped repair graph");
  }
  auto v = baseline;
  v.design = physical;
  auto& d = v.design;
  d.node_x = scope.x;
  d.node_y = scope.y;
  state.prects = v.prects;
  state.net_weights = v.weights;
  const Geometry_view geometry{v, d};
  snapshot_frame(state.floorplan, geometry);
  std::map<std::string, Node> cloned;
  for (auto n : state.graph->body().nodes()) {
    cloned.emplace(std::string(n.get_name()), n);
  }
  for (size_t i = 0; i < v.cells.size(); ++i) {
    auto& cell = v.cells[i];
    cell.node = cloned.at(cell.name);
    cell.place = geometry.pose(i);
    cell.node.attr(attrs::place).set(cell.place);
  }
  const auto limits = scoped_sizing_widths(v, scope);
  auto settings = options;
  settings.full = false;
  const auto refresh = [&](Result& trial) {
    for (const auto& component : trial.floorplan.components) {
      const auto i = v.cell.at(component.name);
      auto& cell = v.cells[i];
      if (cell.macro == component.macro) {
        continue;
      }
      if (!limits.contains(component.name) || component.place.width > limits.at(component.name) || component.place.height != cell.place.height) {
        throw std::logic_error("sizing exceeded its mutation scope");
      }
      cell.macro = component.macro;
      cell.place.width = component.place.width;
      cell.node.attr(attrs::place).set(cell.place);
      d.node_size_x[i] = cell.place.width;
      for (int k = d.flat_node2pin_start[i]; k < d.flat_node2pin_start[i + 1]; ++k) {
        const int id = d.flat_node2pin[k];
        const auto& pin = v.pins[id].pin;
        std::tie(d.pin_offset_x[id], d.pin_offset_y[id]) = placement_pin_offset(tech.macros.at(cell.macro), pin, cell.place.orientation, tech.dbu);
        v.rc_pin_types[id] = hash_text(pin.view(), hash_text(cell.macro));
      }
    }
    trial.pin_locations.clear();
    trial.parasitics = estimate_rc(geometry, tech, settings, &trial.pin_locations, nullptr, nullptr, false);
    record_poses(*trial.parasitics, geometry);
  };
  const auto evaluate = [&](const Result& trial) {
    session->solver_timing_call(true);
    auto feedback = prects_data_timing(settings.gui_evaluate({trial.graph, trial.parasitics, v.ignored}), v.ignored);
    if (!feedback.wns || !feedback.tns) {
      throw std::runtime_error("scoped repair requires a constrained full evaluation");
    }
    return feedback;
  };
  session->begin_terminal_repair({true, false, true});
  refresh(state);
  auto feedback = evaluate(state);
  unsigned trials = 0;
  while (trials < scope.trials) {
    ++trials;
    const auto sized = resize_floorplan(state, settings, feedback, evaluate, refresh, &limits);
    if (!sized.accepted) {
      break;
    }
    feedback = sized.timing;
  }
  std::vector<std::string> changed;
  for (const auto& name : scope.nodes) {
    const auto i = v.cell.at(name);
    if (v.cells[i].macro != baseline.cells[i].macro) {
      changed.push_back(name);
    }
  }
  session->set_repair_trials(trials, changed);
  session->begin_phase(gui_scene(v, tech, "repair_result", options), d.node_x.data(), d.node_y.data(), d.node_x.size(), false);
  gui::Stats stats;
  stats.hpwl_um = gui_hpwl_um(d, d.node_x.data(), d.node_y.data(), tech.dbu);
  const gui::Map_provider maps = [&](const std::string& kind, const gui::Frame& f) { return gui_map(kind, d, f.x.data(), f.y.data(), f.x.size(), env); };
  const auto timing = gui_timing_provider(&v, &tech, &settings, &state, &d, d.node_x.data(), d.node_y.data(), d.node_x.size(), &env);
  session->gate("repair_result", d.node_x.data(), d.node_y.data(), d.node_x.size(), stats, &maps, &timing);
}
}  // namespace place_impl
namespace {
thread_local std::string_view local_gp_reason;  // valid for the duration of the ordinary solver call
}  // namespace
namespace place_impl {
// Eligible snapshot and automatic sessions keep serial stages in the clean numeric owner from
// their first iteration. A replay worker keeps the ordinary implementation as an independent reference.
dp::Result gui_native_place(dp::Design& design, const dp::Options& control, const Options& options, const std::function<bool()>& idle_pulls) {
  if (options.gui) {
    const auto& cfg = options.gui->config();
    if (cfg.explore_worker != "replay" && cfg.snapshot_available && !cfg.batch_worker && !cfg.worker_args.empty()) {
      std::string why;
      if (auto result = gui::run_native_gp(cfg.worker_args.front(), design, control, why, idle_pulls)) {
        return std::move(*result);
      }
      struct Restore_reason {
        std::string_view previous;
        ~Restore_reason() { local_gp_reason = previous; }
      } restore{std::exchange(local_gp_reason, std::string_view(why))};
      return dreamplace(design, control);
    }
  }
  return dreamplace(design, control);
}
void gui_attach(dp::Options& control, const Options& options, View& v, const ph::Technology& tech, const Result& result, const std::string& phase,
                gui::Intent_provider intent) {
  auto session = options.gui;
  if (!session) {
    return;
  }
  auto& d = v.design;
  const double dbu = tech.dbu;
  session->begin_phase(gui_scene(v, tech, phase, options), d.node_x.data(), d.node_y.data(), d.node_x.size());
  if (!options.route_handoff) {
    session->set_legalizer(gui_legalizer(v, tech, options));
  }
  session->set_intent_provider(std::move(intent));
  session->set_fork_builder([vp = &v, tp = &tech](const gui::Fork_request& r) { return gui_fork_build(*vp, *tp, r); });
  auto env = gui_map_environment(v, tech, options, control);
  gui::Stats start;
  start.hpwl_um = gui_hpwl_um(d, d.node_x.data(), d.node_y.data(), dbu);
  const gui::Map_provider start_maps = [&](const std::string& k, const gui::Frame& f) { return gui_map(k, d, f.x.data(), f.y.data(), f.x.size(), *env); };
  const auto start_timing = gui_timing_provider(&v, &tech, &options, &result, &d, d.node_x.data(), d.node_y.data(), d.node_x.size(), env.get());
  if (phase == "fp" || phase == "macro") {
    session->set_orientation_provider([&](const gui::Orientation_edits& flips) {
      for (const auto& [index, name] : flips) {
        const auto pose = ph::parse_orientation(name);
        dp::set_orientation_unchecked(d, index, native_orientation(pose));
        v.cells.at(index).place.orientation = pose;
      }
    });
  }
  auto pending = std::make_shared<gui::Edits>(session->gate(phase, d.node_x.data(), d.node_y.data(), d.node_x.size(), start, &start_maps, &start_timing));
  session->set_orientation_provider({});
  gui_scoped_repair(*pending, v, d, tech, options, result, *env);
  (void)gui_fence_edits(*pending, v, *session);
  gui_apply_positions(d, *pending);
  gui_fixed_macro_moves(*pending, v, tech, d, *session, &d);  // moved at this gate: where the solve starts from
  control.interact_interval = std::max(1, session->config().poll);
  control.interact_centroids = !d.centroid_groups.empty();
  control.interact_optimizer_identity = true;
  const View* vp = &v;
  View* vm = &v;  // a fixed macro the user moves in the page: the placement's record of its pose follows
  const ph::Technology* tp = &tech;
  const Options* op = &options;
  const Result* rp = &result;
  control.interact = [session, pending, dbu, env, vp, vm, tp, op, rp, previous = 0, x = std::vector<double>{},
                      y = std::vector<double>{}](const dp::InteractView& view) mutable {
    gui::Stats st;
    // A warm start can use a nonzero iteration offset. Its first poll follows one step.
    st.optimizer_identity = view.optimizer_identity;
    st.native_gp = gui::native_gp_available();
    st.native_gp_reason = local_gp_reason;
    st.gp_steps = view.first ? 1 : std::max(0, view.iteration - previous);
    previous = view.iteration;
    const auto movable = size_t(view.design->num_movable);
    // The native GP frame uses padded origins for fixed macros. The reference
    // design retains their physical body origins across the solve.
    x.assign(view.x, view.x + view.count);
    y.assign(view.y, view.y + view.count);
    for (size_t i = movable; i < x.size() && i < view.design->node_macro.size(); ++i) {
      if (view.design->node_macro[i]) {
        x[i] = view.design->node_x[i];
        y[i] = view.design->node_y[i];
      }
    }
    st.hpwl_um = gui_hpwl_um(*view.design, x.data(), y.data(), dbu);
    const gui::Map_provider maps
        = [&](const std::string& k, const gui::Frame& f) { return gui_map(k, *view.design, f.x.data(), f.y.data(), f.x.size(), *env); };
    const auto timing = gui_timing_provider(vp, tp, op, rp, view.design, x.data(), y.data(), x.size(), env.get());
    if (view.centroids) {
      for (const auto& c : *view.centroids) {
        st.centroids.push_back({c.x, c.y, c.radius});
      }
    }
    if (view.finishing) {
      st.iteration = view.iteration;
      auto end = session->gp_end(x.data(), y.data(), x.size(), st, &maps, &timing);
      gui_scoped_repair(end.edits, *vp, *view.design, *tp, *op, *rp, *env);
      gui_fixed_macro_moves(end.edits, *vm, *tp, *view.design, *session);
      auto boxes = gui_fence_edits(end.edits, *vm, *session);
      auto update = gui_update(end.edits);
      update.boxes = std::move(boxes);
      update.extend = end.extend;
      return update;
    }
    auto edits = session->poll(view.iteration, x.data(), y.data(), x.size(), st, &maps, &timing);
    gui_scoped_repair(edits, *vp, *view.design, *tp, *op, *rp, *env);
    gui_fixed_macro_moves(edits, *vm, *tp, *view.design, *session);
    if (view.first) {
      // A new place() call (the GP, then any retry or burst) holds nothing yet: re-send every pin of this phase.
      auto all = session->all_pins();
      for (const auto& p : edits.pins) {
        std::erase_if(all.pins, [&](const auto& q) { return q.node == p.node; });
      }
      edits.pins.insert(edits.pins.end(), all.pins.begin(), all.pins.end());
      for (const auto& c : edits.centroids) {
        std::erase_if(all.centroids, [&](const auto& q) { return q.group == c.group; });
      }
      edits.centroids.insert(edits.centroids.end(), all.centroids.begin(), all.centroids.end());
    }
    pending->pins.clear();
    auto boxes = gui_fence_edits(edits, *vm, *session);
    auto update = gui_update(edits);
    update.boxes = std::move(boxes);
    return update;
  };
  const auto prior = control.before_legalize;
  const bool macro_only = control.macro_only_legalize;
  control.before_legalize = [prior, session, macro_only, dbu, env, vp, tp, op, rp](dp::Design& physical) {
    if (prior) {
      prior(physical);
    }
    gui::Stats st;
    st.hpwl_um = gui_hpwl_um(physical, physical.node_x.data(), physical.node_y.data(), dbu);
    const gui::Map_provider maps = [&](const std::string& k, const gui::Frame& f) { return gui_map(k, physical, f.x.data(), f.y.data(), f.x.size(), *env); };
    const auto timing = gui_timing_provider(vp, tp, op, rp, &physical, physical.node_x.data(), physical.node_y.data(), physical.node_x.size(), env.get());
    auto edits
        = session->gate(macro_only ? "macro_legalize" : "legalize", physical.node_x.data(), physical.node_y.data(), physical.node_x.size(), st, &maps, &timing);
    gui_scoped_repair(edits, *vp, physical, *tp, *op, *rp, *env);
    gui_apply_positions(physical, edits);
    // This gate may add, release or suspend pins after the last GP poll
    // (or without any GP iterations). Reserve the current active anchors.
    auto held = session->all_pins(true);
    gui_apply_positions(physical, held);
    gui_legal_macro_holds(physical, held.pins, *vp, *tp, session.get());
    gui_legalization_holds(physical, held.pins);
  };
}
}  // namespace place_impl
namespace {
// Interactive fork: the cells of a region as a design of their own. The netlist comes from the placer's own bit-level
// connectivity (View::nets), so buffers and ties added by the flow so far are real cells of it; every net that
// crosses the region becomes a top port of the new design, fixed in its floorplan DEF where the net crossed the box.
// Nets from a real top input / to a real top output keep that port's name, so the SDC still applies to them.
gui::Fork_files gui_fork_build(const View& v, const ph::Technology& tech, const gui::Fork_request& req) {
  gui::Fork_files out;
  const auto fail = [&](std::string why) {
    out.error = std::move(why);
    return out;
  };
  const auto& scene = *req.scene;
  const auto& frame = *req.frame;
  std::set<std::string> region(req.cells.begin(), req.cells.end());
  std::map<std::string, const Cell*> mine;
  struct Port_bit {
    std::string port;
    int bit, width;
  };
  std::map<Endpoint, Port_bit> input_bits, output_bits;
  for (const auto& name : req.cells) {
    const auto it = v.cell.find(name);
    if (it == v.cell.end()) {
      return fail("cell " + name + " is not in the placement netlist");
    }
    const auto& c = v.cells.at(it->second);
    const auto io = c.node.get_subnode_io();
    if (!io) {
      return fail("cell " + name + " has no master declaration");
    }
    const auto describe = [&](const auto& ports, auto& bits) {
      for (const auto& port : ports) {
        const int width = std::max(1, int(port.bits));
        for (int bit = 0; bit < width; ++bit) {
          bits.emplace(Endpoint{name, bit_name(port.name, width, bit)}, Port_bit{port.name, bit, width});
        }
      }
    };
    describe(io->get_input_pin_decls(), input_bits);
    describe(io->get_output_pin_decls(), output_bits);
    mine.emplace(name, &c);
  }
  // Where an endpoint is in the parent (center of a cell, the pin of a terminal), from the live frame.
  const auto position = [&](const Endpoint& e) -> std::optional<std::pair<double, double>> {
    const auto f = scene.index.find(e.instance == "PIN" ? e.pin : e.instance);
    if (f == scene.index.end() || size_t(f->second) >= frame.x.size()) {
      return std::nullopt;
    }
    const auto i = size_t(f->second);
    return std::pair{double(frame.x[i]) + scene.nodes[i].w / 2, double(frame.y[i]) + scene.nodes[i].h / 2};
  };
  // The core: the box snapped inward to complete rows and sites of the parent's rows.
  std::vector<ph::Row> rows;
  for (const auto& r : v.fp.rows) {
    const auto site = tech.sites.find(r.site);
    if (site == tech.sites.end() || r.step <= 0) {
      continue;
    }
    const auto height = int64_t(std::llround(site->second.height * tech.dbu));
    if (double(r.y) < req.box.yl || double(r.y + height) > req.box.yh) {
      continue;
    }
    const auto first = std::max<int64_t>(0, int64_t(std::ceil((req.box.xl - double(r.x)) / double(r.step) - 1e-9)));
    const auto last = std::min<int64_t>(r.count, int64_t(std::floor((req.box.xh - double(r.x)) / double(r.step) + 1e-9)));
    if (last - first < 1) {
      continue;
    }
    auto row = r;
    row.x = r.x + first * r.step;
    row.count = last - first;
    rows.push_back(std::move(row));
  }
  if (rows.empty()) {
    return fail("the region holds no complete row; make it taller");
  }
  // Keep a rectangle: the columns every kept row has, and the longest run of consecutive rows.
  std::ranges::sort(rows, {}, &ph::Row::y);
  int64_t x0 = rows.front().x, x1 = rows.front().x + rows.front().count * rows.front().step;
  for (const auto& r : rows) {
    x0 = std::max(x0, r.x);
    x1 = std::min(x1, r.x + r.count * r.step);
  }
  if (x1 <= x0) {
    return fail("the rows of the region share no columns");
  }
  for (auto& r : rows) {
    r.count = (x1 - x0) / r.step;
    r.x = x0;
  }
  int64_t y0 = rows.front().y, y1 = rows.back().y + 1;
  {
    const auto site = tech.sites.at(rows.back().site);
    y1 = rows.back().y + int64_t(std::llround(site.height * tech.dbu));
  }
  out.core = {double(x0), double(y0), double(x1), double(y1)};
  // Nets: classify each by where its driver and sinks are.
  struct Port {
    std::string name;
    bool input = false;
    double x = 0, y = 0;  // where the net crossed the core (the parent's position, snapped to the core edge)
  };
  std::vector<Port> ports;
  std::map<std::string, size_t> port_of;
  const auto edge_point = [&](double px, double py) {
    const auto& b = out.core;
    double cx = std::clamp(px, b.xl, b.xh), cy = std::clamp(py, b.yl, b.yh);
    if (cx > b.xl && cx < b.xh && cy > b.yl && cy < b.yh) {  // inside: the nearest edge
      const double dl = cx - b.xl, dr = b.xh - cx, db = cy - b.yl, dt = b.yh - cy;
      const double m = std::min({dl, dr, db, dt});
      (m == dl ? cx = b.xl : m == dr ? cx = b.xh : m == db ? cy = b.yl : cy = b.yh);
    }
    return std::pair{cx, cy};
  };
  const auto add_port = [&](const std::string& name, bool input, const std::vector<std::pair<double, double>>& far) {
    if (port_of.contains(name)) {
      return;
    }
    double sx = 0, sy = 0;
    for (const auto& [px, py] : far) {
      sx += px;
      sy += py;
    }
    const auto n = far.empty() ? 1.0 : double(far.size());
    const auto [ex, ey] = edge_point(far.empty() ? (out.core.xl + out.core.xh) / 2 : sx / n, far.empty() ? out.core.yl : sy / n);
    port_of.emplace(name, ports.size());
    ports.push_back({name, input, ex, ey});
  };
  struct Net_use {
    Endpoint driver;
    std::vector<Endpoint> inside;        // sinks in the region
    std::string in_port;                 // the region's input port feeding them (driver outside)
    std::vector<std::string> out_ports;  // output ports this (inside) driver feeds
  };
  std::vector<Net_use> uses;
  size_t cut_in = 0, cut_out = 0;
  for (const auto& [driver, sinks] : v.nets) {
    const bool driver_in = driver.constant < 0 && driver.instance != "PIN" && region.contains(driver.instance);
    Net_use use;
    use.driver = driver;
    std::vector<std::pair<double, double>> far_sinks;
    bool outside_sink = false;
    for (const auto& s : sinks) {
      if (s.instance != "PIN" && region.contains(s.instance)) {
        use.inside.push_back(s);
      } else if (s.instance == "PIN") {
        if (driver_in) {
          const auto at = position(s);
          add_port(s.pin, false, at ? std::vector{*at} : std::vector<std::pair<double, double>>{});
          use.out_ports.push_back(s.pin);
        }
      } else if (driver_in) {
        outside_sink = true;
        if (const auto at = position(s)) {
          far_sinks.push_back(*at);
        }
      }
    }
    if (driver_in) {
      if (outside_sink) {
        const auto name = std::format("cut_out_{}", cut_out++);
        add_port(name, false, far_sinks);
        use.out_ports.push_back(name);
      }
      if (use.inside.empty() && use.out_ports.empty()) {
        continue;
      }
    } else {
      if (use.inside.empty()) {
        continue;
      }
      if (driver.constant < 0) {
        const auto name = driver.instance == "PIN" ? driver.pin.str() : std::format("cut_in_{}", cut_in++);
        const auto at = position(driver);
        add_port(name, true, at ? std::vector{*at} : std::vector<std::pair<double, double>>{});
        use.in_port = name;
      }
    }
    uses.push_back(std::move(use));
  }
  out.cells = mine.size();
  out.inputs = std::ranges::count_if(ports, [](const auto& p) { return p.input; });
  out.outputs = ports.size() - out.inputs;
  out.top = std::filesystem::path(req.dir).filename().string();
  // The netlist: masters declared as in the parent, one node per cell, one connection per net sink.
  hhds::GraphLibrary library;
  std::map<std::string, std::shared_ptr<hhds::GraphIO>> masters;
  for (const auto& [name, c] : mine) {
    if (masters.contains(c->macro)) {
      continue;
    }
    const auto src = c->node.get_subnode_io();
    auto dst = library.create_io(c->macro);
    for (const auto& d : src->get_input_pin_decls()) {
      dst->add_input(d.name, d.port_id);
      dst->set_bits(d.name, std::max(1, int(d.bits)));
    }
    for (const auto& d : src->get_output_pin_decls()) {
      dst->add_output(d.name, d.port_id);
      dst->set_bits(d.name, std::max(1, int(d.bits)));
    }
    masters.emplace(c->macro, dst);
  }
  auto top = library.create_io(out.top);
  {
    hhds::Port_id next = 0;
    for (const auto& p : ports) {
      p.input ? top->add_input(p.name, next++) : top->add_output(p.name, next++);
      top->set_bits(p.name, 1);
    }
  }
  auto graph = top->create_graph();
  std::map<std::string, Node> nodes;
  for (const auto& [name, c] : mine) {
    auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
    node.set_subnode(masters.at(c->macro));
    node.set_name(name);
    nodes.emplace(name, node);
  }
  std::map<std::pair<std::string, std::string>, Pin> driver_pins;
  std::map<std::pair<std::string, std::string>, std::vector<Pin>> sink_pins;
  for (const auto& use : uses) {
    Pin d;
    if (use.driver.constant >= 0) {
      d = gu::create_const(*graph, *Dlop::create_integer(use.driver.constant));
    } else if (use.in_port.empty()) {
      const auto found = output_bits.find(use.driver);
      if (found == output_bits.end()) {
        return fail("cannot bind region driver " + use.driver.label());
      }
      const auto& bit = found->second;
      auto& slot = driver_pins[{use.driver.instance, bit.port}];
      if (slot.is_invalid()) {
        slot = nodes.at(use.driver.instance).create_driver_pin(bit.port);
        gu::set_bits(slot, bit.width);
        gu::set_unsign(slot);
      }
      d = bit.width == 1 ? slot : one_bit_of(*graph, slot, bit.bit);
    } else {
      d = graph->get_input_pin(use.in_port);
      gu::set_bits(d, 1);
    }
    for (const auto& s : use.inside) {
      const auto found = input_bits.find(s);
      if (found == input_bits.end()) {
        return fail("cannot bind region sink " + s.label());
      }
      const auto& bit = found->second;
      auto& bits = sink_pins[{s.instance, bit.port}];
      bits.resize(bit.width);
      if (!bits[bit.bit].is_invalid()) {
        return fail("multiple drivers for region sink " + s.label());
      }
      bits[bit.bit] = d;
    }
    for (const auto& name : use.out_ports) {
      graph->get_output_pin(name).connect_driver(d);
    }
  }
  for (const auto& [sink, bits] : sink_pins) {
    auto target = nodes.at(sink.first).create_sink_pin(sink.second);
    if (bits.size() == 1) {
      target.connect_driver(bits.front());
      continue;
    }
    if (std::ranges::any_of(bits, [](const auto& bit) { return bit.is_invalid(); })) {
      return fail("region is missing drivers for bus " + sink.first + "/" + sink.second);
    }
    auto concat = gu::create_typed_node(*graph, Ntype_op::Concat);
    const auto one = gu::create_const(*graph, *Dlop::create_integer(1));
    for (int lane = 0; lane < int(bits.size()); ++lane) {
      concat.create_sink_pin(2 * lane).connect_driver(bits[bits.size() - 1 - lane]);
      concat.create_sink_pin(2 * lane + 1).connect_driver(one);
    }
    auto bus = concat.create_driver_pin(0);
    gu::set_bits(bus, bits.size());
    gu::set_unsign(bus);
    target.connect_driver(bus);
  }
  std::filesystem::create_directories(req.dir);
  out.net_dir = req.dir + "/net";
  library.save(out.net_dir);
  // The floorplan: the rows of the region and the boundary pins, FIXED where the nets crossed. Pin shapes come from a
  // terminal of the parent (same layer and size).
  if (v.fp.terminals.empty()) {
    return fail("the design has no IO pins to take a pin shape from");
  }
  ph::Floorplan fp;
  fp.design = out.top;
  fp.dbu = v.fp.dbu;
  fp.die = {out.core.xl, out.core.yl, out.core.xh, out.core.yh};
  fp.rows = rows;
  fp.tracks = v.fp.tracks;
  ph::Placement_blockage exterior;
  const auto freeze = [&](double xl, double yl, double xh, double yh) {
    const ph::Rect clipped{std::max(xl, out.core.xl), std::max(yl, out.core.yl), std::min(xh, out.core.xh), std::min(yh, out.core.yh)};
    if (clipped.xl < clipped.xh && clipped.yl < clipped.yh) {
      exterior.rectangles.push_back(clipped);
    }
  };
  for (const auto& box : scene.exclusions) {
    freeze(box.xl, box.yl, box.xh, box.yh);
  }
  for (size_t i = 0; i < scene.nodes.size(); ++i) {
    const auto& node = scene.nodes[i];
    if (!node.movable && !node.exclusion && node.kind != gui::Kind::io && !region.contains(node.name)) {
      const bool macro = node.kind == gui::Kind::macro || node.kind == gui::Kind::fixed;
      const auto hx = macro ? scene.halo_x : 0, hy = macro ? scene.halo_y : 0;
      freeze(frame.x[i] - hx, frame.y[i] - hy, frame.x[i] + node.w + hx, frame.y[i] + node.h + hy);
    }
  }
  if (!exterior.rectangles.empty()) {
    fp.blockages.push_back(std::move(exterior));
  }
  for (const auto& p : ports) {
    auto t = v.fp.terminals.front();
    t.name = p.name;
    t.net = p.name;
    t.direction = p.input ? "INPUT" : "OUTPUT";
    t.status = ph::Status::FIXED;
    t.x = int64_t(std::llround(p.x));
    t.y = int64_t(std::llround(p.y));
    t.orientation = ph::Orientation::N;
    fp.terminals.push_back(std::move(t));
  }
  out.floorplan = req.dir + "/floorplan.def";
  ph::write_def(fp, out.floorplan);
  // Where every cell was in the parent: the region's own placement starts from it.
  out.seed = req.dir + "/seed.tsv";
  {
    std::ofstream seed(out.seed);
    for (const auto& [name, c] : mine) {
      if (const auto f = scene.index.find(name); f != scene.index.end() && size_t(f->second) < frame.x.size()) {
        seed << name << '\t' << std::llround(frame.x[size_t(f->second)]) << '\t' << std::llround(frame.y[size_t(f->second)]) << '\n';
      }
    }
  }
  return out;
}
// post-legalization edit mode. After the final legalization the session lets the user move cells and
// macros; the edits of one "Apply" are re-placed by the ECO windowed placer (a few GP iterations with the moved
// objects held, then legalization, no detailed placement), confined to the Region_mesh region that holds each object.
// A move that crosses a region requests an explicit relaxation scope. The flow runs several final passes (restarts, region
// experiments); the user edits once, and every later pass re-applies the recorded edits without blocking.
using Named_edits = std::vector<std::pair<std::string, std::pair<double, double>>>;
void check_gui_chunk_edits(const View& view, const ph::Floorplan& frame) {
  if (!view.partitioned()) {
    return;
  }
  const auto regions = chunk_regions(view, *view.chunk_homes, frame);
  for (size_t i = 0; i < regions.size(); ++i) {
    const auto& c = frame.components[i];
    const auto& p = c.place;
    if (!chunk_contains(regions[i], {double(p.x), double(p.y), double(p.x + p.width), double(p.y + p.height)})) {
      throw std::runtime_error("edit extends outside assigned chunk for " + c.name);
    }
  }
}

void gui_apply_exact_edits(View& view, const ph::Technology& tech, const Options& options, const Named_edits& edits) {
  auto original = view.cells;
  try {
    for (const auto& [name, position] : edits) {
      const auto it = view.cell.find(name);
      if (it == view.cell.end()) {
        throw std::runtime_error("accepted placement instance is missing: " + name);
      }
      auto& cell = view.cells[it->second];
      if (options.fixed_macro_poses && std::ranges::any_of(*options.fixed_macro_poses, [&](const auto& pose) {
            return pose.name == name && (cell.place.x != std::llround(position.first) || cell.place.y != std::llround(position.second));
          })) {
        throw std::runtime_error("accepted placement conflicts with saved fixed constraints for " + name);
      }
      cell.place.x = std::llround(position.first);
      cell.place.y = std::llround(position.second);
      if (tech.macros.at(cell.macro).klass.starts_with("CORE")) {
        const auto row = std::ranges::find_if(view.fp.rows, [&](const auto& site) {
          return cell.place.y == site.y && cell.place.x >= site.x && cell.place.x + cell.place.width <= site.x + site.step * site.count;
        });
        if (row == view.fp.rows.end() || !apply_row_orientation(cell, tech, row->orientation)) {
          throw std::runtime_error("accepted placement cannot use the selected row for " + name);
        }
      }
    }
    auto floorplan = view.fp;
    floorplan.components.clear();
    for (const auto& cell : view.cells) {
      floorplan.components.push_back({cell.name, cell.macro, cell.place});
    }
    check_gui_chunk_edits(view, floorplan);
    check_legality(tech, floorplan, options);
    make_arrays(view, tech);
    const auto& journal = options.gui->config().experiment_path;
    if (!journal.empty()) {
      const auto file = fs::path(journal).parent_path() / "constraints.json";
      auto bundle = fs::is_regular_file(file) ? metadata::Bundle::read(file.string()) : metadata::Bundle(options.metadata ? options.metadata->json() : "[]");
      const auto design = std::string(view.fp.design);
      const auto existing = bundle.select("livehd.placement.constraints", design);
      if (existing.size() > 1) {
        throw std::runtime_error("multiple placement constraints records for " + design);
      }
      rapidjson::Document record(rapidjson::kObjectType);
      auto& alloc = record.GetAllocator();
      if (existing.empty()) {
        record.AddMember("class", "livehd.placement.constraints", alloc)
            .AddMember("id", "accepted", alloc)
            .AddMember("design", rapidjson::Value(design.c_str(), alloc), alloc)
            .AddMember("schema_version", 1, alloc)
            .AddMember("dbu_per_um", tech.dbu, alloc)
            .AddMember("macros", rapidjson::Value(rapidjson::kArrayType), alloc);
      } else {
        record.CopyFrom(*existing.front(), alloc);
        if (!record.HasMember("macros") || !record["macros"].IsArray()) {
          throw std::runtime_error("invalid macros in saved placement constraints");
        }
      }
      auto& macros = record["macros"];
      for (const auto& [name, position] : edits) {
        const auto& cell = view.cells.at(view.cell.at(name));
        if (!ph::hard_macro(tech.macros.at(cell.macro))) {
          continue;
        }
        for (auto it = macros.Begin(); it != macros.End();) {
          if (it->IsObject() && it->HasMember("name") && (*it)["name"] == name.c_str()) {
            it = macros.Erase(it);
          } else {
            ++it;
          }
        }
        rapidjson::Value pose(rapidjson::kObjectType);
        const auto orientation = ph::orientation_name(cell.place.orientation);
        pose.AddMember("name", rapidjson::Value(name.c_str(), alloc), alloc)
            .AddMember("master", rapidjson::Value(cell.macro.c_str(), alloc), alloc)
            .AddMember("mode", "fixed", alloc)
            .AddMember("frame", "die", alloc)
            .AddMember("orient", rapidjson::Value(orientation.c_str(), alloc), alloc)
            .AddMember("x_um", double(cell.place.x) / tech.dbu, alloc)
            .AddMember("y_um", double(cell.place.y) / tech.dbu, alloc);
        macros.PushBack(pose, alloc);
      }
      bundle.replace(record);
      bundle.write(file.string());
    }
  } catch (...) {
    view.cells = std::move(original);
    make_arrays(view, tech);
    throw;
  }
}
bool gui_apply_edits(View& v, const ph::Technology& tech, const Options& options, const Named_edits& edits, const std::function<std::vector<int>()>& macros,
                     const std::function<std::vector<Region_io>()>& ios) {
  auto session = options.gui;
  if (options.route_handoff) {
    session->set_note("region legalization requires synth.place.legalize=true in a placement-only run");
    return false;
  }
  make_arrays(v, tech);
  auto& d = v.design;
  ph::Floorplan reference = v.fp;
  reference.components.clear();
  for (const auto& c : v.cells) {
    reference.components.push_back({c.name, c.macro, c.place});
  }
  const auto mesh
      = Region_mesh::build(d, macros(), ios(), region_options_with_tracks(tech, v.fp, options.region, options.legroute_options.route_layers), tech.dbu);
  auto held = session->pin_positions();
  std::vector<std::string> forced;
  std::optional<ph::Rect> window;
  const auto original = v.cells;
  for (const auto& [name, pos] : edits) {
    const auto it = v.cell.find(name);
    if (it == v.cell.end() || int(it->second) >= d.num_movable) {
      continue;
    }
    const auto& c = v.cells[it->second];
    const auto ro = mesh.rect_of(c.place.x + c.place.width / 2., c.place.y + c.place.height / 2.);
    const auto rn = mesh.rect_of(pos.first + c.place.width / 2., pos.second + c.place.height / 2.);
    if (!ro || !rn || *ro != *rn) {
      session->set_note("edit crosses a region boundary; use legalize with an explicit scope");
      return false;
    }
    const auto& r = mesh.rects[size_t(*rn)];
    if (window && (window->xl != r.xl || window->yl != r.yl || window->xh != r.xh || window->yh != r.yh)) {
      session->set_note("edit spans multiple regions; use legalize with an explicit scope");
      return false;
    }
    window = ph::Rect{r.xl, r.yl, r.xh, r.yh};
    forced.push_back(name);
    held[name] = pos;
  }
  if (forced.empty()) {
    return false;
  }
  for (const auto& name : forced) {
    auto& pose = v.cells[v.cell.at(name)].place;
    const auto& [x, y] = held.at(name);
    pose.x = std::llround(x);
    pose.y = std::llround(y);
  }
  Eco_stats eco;
  try {
    local_place(v, tech, options, reference, forced, eco, &*window, &held, true);
    auto frame = v.fp;
    frame.components.clear();
    for (const auto& c : v.cells) {
      frame.components.push_back({c.name, c.macro, c.place});
    }
    check_gui_chunk_edits(v, frame);
    check_legality(tech, frame, options);
    std::map<std::string, std::array<std::int64_t, 3>> legal;
    for (const auto& c : v.cells) {
      legal.emplace(c.name, std::array<std::int64_t, 3>{c.place.x, c.place.y, static_cast<std::int64_t>(c.place.orientation)});
    }
    session->set_placement(std::move(legal));
    session->set_note(std::format("edit applied within its region ({} moved)", eco.moved));
    return true;
  } catch (const std::exception& error) {
    v.cells = original;
    session->set_note(std::string("edit not applied: ") + error.what());
    make_arrays(v, tech);
    return false;
  }
}
}  // namespace
namespace place_impl {
void gui_edit_mode(View& v, const ph::Technology& tech, const Options& options, const Result& result, const std::function<std::vector<int>()>& macros,
                   const std::function<std::vector<Region_io>()>& ios) {
  auto session = options.gui;
  if (!session || v.fp.rows.empty()) {
    return;
  }
  if (session->edit_left()) {  // a later pass: the user already edited; reproduce the edits on this pass's placement
    for (const auto& [name, position] : session->recorded_edits(true)) {
      const auto found = v.cell.find(name);
      if (found == v.cell.end() || v.cells[found->second].place.x != std::llround(position.first)
          || v.cells[found->second].place.y != std::llround(position.second)) {
        throw std::runtime_error("later placement lost the accepted fixed macro pose for " + name);
      }
    }
    if (const auto recorded = session->recorded_edits(); !recorded.empty()) {
      gui_apply_edits(v, tech, options, recorded, macros, ios);
    }
    return;
  }
  for (int round = 0; round < 10000; ++round) {
    make_arrays(v, tech);
    auto& d = v.design;
    session->begin_phase(gui_scene(v, tech, "edit", options), d.node_x.data(), d.node_y.data(), d.node_x.size(), false);
    session->set_legalizer(gui_legalizer(v, tech, options));
    Gui_map_env env;
    env.bins = 32;
    gui::Stats st;
    st.hpwl_um = gui_hpwl_um(d, d.node_x.data(), d.node_y.data(), tech.dbu);
    const gui::Map_provider maps = [&](const std::string& k, const gui::Frame& f) { return gui_map(k, d, f.x.data(), f.y.data(), f.x.size(), env); };
    const auto timing = gui_timing_provider(&v, &tech, &options, &result, &d, d.node_x.data(), d.node_y.data(), d.node_x.size(), &env);
    const auto waited = session->edit_wait(d.node_x.data(), d.node_y.data(), d.node_x.size(), st, &maps, &timing);
    gui_scoped_repair(waited.edits, v, d, tech, options, result, env);
    if (!waited.again) {
      return;
    }
    Named_edits exact;
    for (const auto& pose : waited.edits.exact_positions) {
      exact.push_back({
          v.cells.at(pose.node).name, {pose.x, pose.y}
      });
    }
    if (!exact.empty()) {
      gui_apply_exact_edits(v, tech, options, exact);
      // The accepted cells seed downstream optimizations. Replaying their old
      // positions after a netlist change could collide with new repair cells.
      std::erase_if(exact, [&](const auto& edit) { return !ph::hard_macro(tech.macros.at(v.cells.at(v.cell.at(edit.first)).macro)); });
      session->record_edits(exact, true);
    }
    Named_edits edits;
    for (const auto& pin : waited.edits.moves.empty() ? waited.edits.pins : waited.edits.moves) {
      if (pin.node >= 0 && size_t(pin.node) < v.cells.size() && pin.node < d.num_movable) {
        edits.push_back({
            v.cells[size_t(pin.node)].name, {pin.x, pin.y}
        });
      }
    }
    if (gui_apply_edits(v, tech, options, edits, macros, ios)) {
      session->record_edits(edits);
    }
  }
}
}  // namespace place_impl
// Entered directly from main, before creating the compiler, GUI or runtime pools.
// Initialization uses only the serial numeric timer and parses its Liberty data.
// Check the process invariant as well in case a linked runtime started threads.
static bool single_owner_thread() {
#ifdef __APPLE__
  thread_act_array_t threads;
  mach_msg_type_number_t count = 0;
  if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) {
    return false;
  }
  for (mach_msg_type_number_t i = 0; i < count; ++i) {
    mach_port_deallocate(mach_task_self(), threads[i]);
  }
  vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threads), count * sizeof(thread_t));
  return count == 1;
#else
  return std::distance(fs::directory_iterator("/proc/self/task"), fs::directory_iterator{}) == 1;
#endif
}
int gui::serve_frozen_owner(int fd, int parent, uint64_t native_identity) {
  if (fd < 3 || parent <= 1 || getppid() != parent) {
    return 1;
  }
  // The controller channel is the only descriptor a snapshot owner needs.
  if (fd != 3 && dup2(fd, 3) < 0) {
    return 1;
  }
  fd = 3;
#if defined(__GLIBC__) && defined(__USE_MISC) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 34))
  closefrom(4);
#else
#ifdef __APPLE__
  constexpr auto fd_directory = "/dev/fd";
#else
  constexpr auto fd_directory = "/proc/self/fd";
#endif
  std::vector<int> inherited;
  for (const auto& entry : fs::directory_iterator(fd_directory)) {
    const auto descriptor = std::atoi(entry.path().filename().c_str());
    if (descriptor >= 4) {
      inherited.push_back(descriptor);
    }
  }
  for (int descriptor : inherited) {
    close(descriptor);
  }
#endif
  std::set<pid_t> children;
  const auto owner_pid = getpid();
  try {
    if (!single_owner_thread()) {
      throw std::runtime_error("snapshot owner started with multiple threads");
    }
    auto [kind, checkpoint] = receive_message(fd);
    if (kind == "native_gp" || kind == "native_primary") {
      serve_native_gp(fd, checkpoint, children, single_owner_thread, kind == "native_primary");
      close(fd);
      return 0;
    }
    auto [next, document] = receive_message(fd);
    if (kind != "checkpoint" || next != "document") {
      throw std::runtime_error("invalid checkpoint handshake");
    }
    struct Frozen_inputs {
      dp::Design design;
      Gui_map_env env;
      std::vector<std::string> labels;
      Prects_networks ignored;
    };
    auto frozen = std::make_shared<Frozen_inputs>();
    auto& env = frozen->env;
    std::vector<std::tuple<std::string, double, double>> ios;
    std::vector<std::string> exclusions;
    std::array<double, 4> rc;
    std::string timer_data;
    double dbu, wns, tns, density;
    wire::Decoder a{checkpoint};
    wire::fields(a, timer_data, frozen->labels, exclusions, rc, dbu, wns, tns, density);
    frozen_map_fields(a, frozen->design, env, ios);
    auto clock_rc = rc;
    if (frozen->design.flat_net2pin_start.empty()) {
      throw std::runtime_error("placement checkpoint is missing its net pin offsets");
    }
    frozen->ignored.clock_nets.resize(frozen->design.flat_net2pin_start.size() - 1);
    if (!a.bytes.empty()) {
      std::vector<uint32_t> clocks;
      wire::fields(a, clock_rc, clocks);
      for (const auto n : clocks) {
        frozen->ignored.clock_nets.at(n) = true;
      }
    }
    if (!a.bytes.empty() || frozen->labels.size() != frozen->design.pin2node.size()) {
      throw std::runtime_error("inconsistent placement checkpoint");
    }
    for (auto& [name, x, y] : ios) {
      env.region_ios.push_back({std::move(name), x, y});
    }
    env.init = initialize_route_tables;
    frozen->ignored.pins.insert(exclusions.begin(), exclusions.end());
    std::shared_ptr<timing::fast::Physical_ranker> timer = timing::fast::Physical_ranker::from_frozen_checkpoint(timer_data);
    std::string{}.swap(timer_data);
    std::string{}.swap(checkpoint);
    if (timer->engine()->report().wns_ps != wns || timer->engine()->report().tns_ps != tns) {
      throw std::runtime_error("restored timing totals differ from the live checkpoint");
    }
    const Wire_rc clock_wire{clock_rc[0], clock_rc[1], clock_rc[2], clock_rc[3], {}};
    const Wire_rc wire_rc{rc[0], rc[1], rc[2], rc[3], {}};
    std::shared_ptr<Session> doc = Session::read_result_snapshot(document);
    std::string{}.swap(document);
    const auto scene = doc->scene();
    const Clock_chunk_homes homes(scene && !scene->chunk_plan.empty() ? std::make_shared<const std::string>(scene->chunk_plan) : nullptr);
    std::vector<Chunk_regions> regions;
    if (homes.regions.size() > 1) {
      regions.resize(frozen->design.node_x.size());
      for (const auto& [home, nodes] : scene->chunk_members) {
        for (int i : nodes) {
          regions.at(i) = homes.regions.at(home);
        }
      }
    }
    if (!single_owner_thread()) {
      throw std::runtime_error("timing initialization created worker threads");
    }
    send_message(fd, "ready", {});
    for (;;) {
      auto [op, data] = receive_message(fd);
      if (op == "fork") {
        std::string dir, id, patch, score, relax;
        bool measure_maps = true;
        wire::unpack(data, dir, id, patch, score, relax, measure_maps);
        if (!single_owner_thread()) {
          throw std::runtime_error("snapshot owner lost its single-thread invariant");
        }
        const pid_t child = fork();
        if (child < 0) {
          send_message(fd, "error", "could not fork the placement worker");
          continue;
        }
        if (child == 0) {
          close(fd);
          setpgid(0, 0);
#ifdef __linux__
          if (prctl(PR_SET_PDEATHSIG, SIGKILL) < 0 || getppid() != owner_pid) {
            _exit(2);
          }
#else
          process_group::watch_parent(owner_pid);
#endif
          try {
            Map_provider maps;
            if (measure_maps) {
              maps = [frozen](const std::string& k, const Frame& f) { return gui_map(k, frozen->design, f.x.data(), f.y.data(), f.x.size(), frozen->env); };
            }
            const Timing_provider evaluate = [frozen, timer, scene, wire_rc, clock_wire, dbu](Timing_query& q) {
              const auto& design = frozen->design;
              const auto& labels = frozen->labels;
              const auto& ignored = frozen->ignored;
              const auto rc_start = std::chrono::steady_clock::now();
              const auto& f = *q.frame;
              std::set<int> touched;
              for (size_t i = 0; i < f.x.size(); ++i) {
                if (f.x[i] == design.node_x[i] && f.y[i] == design.node_y[i]) {
                  continue;
                }
                for (int k = design.flat_node2pin_start.at(i); k < design.flat_node2pin_start.at(i + 1); ++k) {
                  touched.insert(design.pin2net.at(design.flat_node2pin.at(k)));
                }
              }
              std::vector<physical::Rc_net> changes;
              for (auto n : touched) {
                std::vector<std::pair<std::string, std::pair<double, double>>> pins;
                for (int k = design.flat_net2pin_start[n]; k < design.flat_net2pin_start[n + 1]; ++k) {
                  const auto p = design.flat_net2pin.at(k), node = design.pin2node.at(p);
                  pins.emplace_back(labels.at(p), std::pair(f.x.at(node) + design.pin_offset_x[p], f.y.at(node) + design.pin_offset_y[p]));
                }
                if (pins.size() >= 2) {
                  changes.push_back(steiner_rc(pins.front().first, pins, ignored.clock_nets.at(n) ? clock_wire : wire_rc, dbu));
                }
              }
              const auto sta_start = std::chrono::steady_clock::now();
              q.rc_s = std::chrono::duration<double>(sta_start - rc_start).count();
              auto feedback = prects_data_timing(timer->evaluate_frozen(changes), ignored);
              q.sta_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - sta_start).count();
              q.endpoints = endpoint_evidence(*scene, f, timer->whatif());
              q.hpwl_um = gui_hpwl_um(design, f.x.data(), f.y.data(), dbu);
              return gui_timing_feedback(feedback, q, placement::Options{});
            };
            const auto store = [path = fs::path(dir)](const std::string& bytes) {
              std::ofstream out(path / "result.tmp", std::ios::binary);
              out.exceptions(std::ios::badbit | std::ios::failbit);
              out.write(bytes.data(), bytes.size());
              out.close();
              fs::rename(path / "result.tmp", path / "result.bin");
            };
            if (relax == "@gp_end") {
              const auto frame = doc->frame();
              if (!frame || !native_identity || frame->stats.optimizer_identity != native_identity) {
                throw std::runtime_error("unmatched native GP snapshot");
              }
              Native_gp_resume continuation;
              continuation.patch = gui_update(doc->prepare_frozen(id, patch, score));
              continuation.finish = [doc, store, maps, evaluate, dbu](const dp::InteractView& end) {
                Stats st;
                st.iteration = end.iteration;
                st.optimizer_identity = end.optimizer_identity;
                st.hpwl_um = gui_hpwl_um(*end.design, end.x, end.y, dbu);
                if (end.centroids) {
                  for (const auto& c : *end.centroids) {
                    st.centroids.push_back({c.x, c.y, c.radius});
                  }
                }
                store(doc->finish_native_gp({end.x, end.x + end.count}, {end.y, end.y + end.count}, st, maps, evaluate));
              };
              continuation.fail = [doc, dir](const std::string& msg) {
                std::ofstream(fs::path(dir) / "work.json") << doc->evaluation_work_json();
                std::ofstream(fs::path(dir) / "error.txt") << msg;
              };
              throw continuation;
            }
            const Legalizer legalize = [&](const Legalize_request& req) { return scoped_relax(frozen->design, req, density, regions); };
            store(doc->run_frozen_timing(id, patch, score, maps, evaluate, relax, legalize));
            _exit(0);
          } catch (const std::exception& e) {
            std::ofstream(fs::path(dir) / "work.json") << doc->evaluation_work_json();
            std::ofstream(fs::path(dir) / "error.txt") << e.what();
            _exit(2);
          }
        }
        setpgid(child, child);
        children.insert(child);
        send_message(fd, "started", wire::pack(child));
      } else {
        const auto child = wire::read<pid_t>(data);
        if (!children.contains(child)) {
          send_message(fd, "error", "unknown placement worker");
          continue;
        }
        if (op == "poll") {
          siginfo_t info{};
          int polled;
          do {
            polled = waitid(P_PID, child, &info, WEXITED | WNOHANG | WNOWAIT);
          } while (polled < 0 && errno == EINTR);
          if (polled < 0) {
            throw std::system_error(errno, std::generic_category(), "poll snapshot worker");
          }
          send_message(fd, "poll", wire::pack(info.si_pid == child));
        } else if (op == "reap") {
          rusage usage{};
          pid_t found;
          do {
            found = wait4(child, nullptr, 0, &usage);
          } while (found < 0 && errno == EINTR);
          if (found != child) {
            throw std::system_error(errno, std::generic_category(), "reap snapshot worker");
          }
          children.erase(child);
          const auto seconds = [](timeval t) { return double(t.tv_sec) + double(t.tv_usec) * 1e-6; };
          uint64_t rss = usage.ru_maxrss;
#ifndef __APPLE__
          rss *= 1024;
#endif
          send_message(fd, "reaped", wire::pack(seconds(usage.ru_utime) + seconds(usage.ru_stime), rss));
        } else {
          send_message(fd, "error", "unknown snapshot operation");
        }
      }
    }
  } catch (const std::exception& e) {
    try {
      send_message(fd, "error", e.what());
    } catch (...) {
    }
  }
  for (const auto p : children) {
    process_group::kill_tree(p);
    while (waitpid(p, nullptr, 0) < 0 && errno == EINTR) {
    }
  }
  close(fd);
  return 0;
}
}  // namespace livehd::placement
