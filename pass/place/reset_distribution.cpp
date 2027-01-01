// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <span>

#include "place_internal.hpp"

// Reset distribution after placement, and the global-route hints and verdict of a placed frame.
namespace livehd::placement {
// How cells of several rows find their sites after the global route.
static Multirow_options late_anchor_controls(const ph::Technology& tech, const ph::Floorplan& frame, const Options& options) {
  Multirow_options anchors;
  anchors.access = options.row_access ? &*options.row_access : nullptr;
  anchors.templates = &options.multirow_templates;
  anchors.occupancy.padding_sites = 0;
  anchors.occupancy.max_density = 1;
  if (!frame.rows.empty()) {
    const auto& row = frame.rows.front();
    const auto& site = tech.sites.at(row.site);
    if (std::llround(site.height * frame.dbu) <= 0 || row.step <= 0) {
      throw std::invalid_argument("late multirow placement requires positive row and site pitches");
    }
    auto& occupancy = anchors.occupancy;
    std::tie(occupancy.macro_halo_x_dbu, occupancy.macro_halo_y_dbu) = placement_cell_halo(options, site, frame.dbu);
  }
  return anchors;
}

Multirow_exchange late_multirow_exchange(const ph::Technology& tech, const ph::Floorplan& frame, const Options& options) {
  return {tech, frame, late_anchor_controls(tech, frame, options)};
}

Multirow_report anchor_late_multirow_cells(const ph::Technology& tech, Result& placed, const Options& options, size_t first_new, bool clock) {
  auto& frame = placed.floorplan;
  const auto added = std::span(frame.components).subspan(first_new);
  if (std::ranges::none_of(added, [&](const auto& c) { return is_multirow_core(tech, tech.macros.at(c.macro), frame); })) {
    return {};
  }
  auto local = frame;
  reserve_multirow_anchors(tech, local, first_new);  // the detailed router keeps these poses. Reserve them only in the working copy
  // Already routed endpoints must keep their sites even if the DEF still says PLACED.
  std::set<Name> wired;
  for (const auto& net : frame.nets) {
    if (!net.wires.empty()) {
      for (const auto& pin : net.connections) {
        wired.insert(pin.instance);
      }
    }
  }
  for (auto& c : std::span(local.components).first(first_new)) {
    if (c.place.status == Status::PLACED && (wired.contains(c.name) || (clock && placed.cells_legal))) {
      c.place.status = Status::FIXED;
    }
  }
  auto anchors = late_anchor_controls(tech, frame, options);
  // Reset flops stay in their local window. Clock and data buffers get a new routing check at their legal sites.
  anchors.window_only = !clock && !options.realizing_buffers;
  if (!frame.rows.empty()) {
    const auto& row = frame.rows.front();
    const auto row_height = std::llround(tech.sites.at(row.site).height * frame.dbu);
    auto& occupancy = anchors.occupancy;
    const auto& site = tech.sites.at(row.site);
    // The buffers of the plan and the reset stages may stand in the macro margins.
    const bool late = std::ranges::all_of(added, [](const auto& c) { return gcell::placed_late(c.name.view()); });
    std::tie(occupancy.macro_halo_x_dbu, occupancy.macro_halo_y_dbu)
        = late ? placement_buffer_halo(options, site, frame.dbu) : placement_cell_halo(options, site, frame.dbu);
    if (placed.buffer_plan && !placed.buffer_plan->empty()) {
      anchors.fit_window = options.realizing_buffers && options.plan_global_buffers;
      anchors.window_rows = placed.buffer_plan->tile_h / row_height;
      anchors.window_sites = placed.buffer_plan->tile_w / row.step;
    }
  }
  Multirow_report packed;
  try {
    packed = anchor_multirow_cells(tech, local, anchors);
  } catch (const Multirow_no_space&) {
    if (!clock) {
      throw;
    }
    // A late tree cannot borrow the sites of the accepted tall cells.
    // Try a compact packing before growing a generated core.
    anchors.compact = true;
    try {
      packed = anchor_multirow_cells(tech, local, anchors);
    } catch (const Multirow_no_space&) {
      if (!options.allow_increase_area || !options.generated_core) {
        throw;
      }
      const double utilization = options.utilization * options.area_step;
      throw Placement_area_restart(utilization, std::min(options.density, utilization + .05));
    }
  }
  for (const auto& anchor : packed.anchors) {
    frame.components[anchor.component] = local.components[anchor.component];
  }
  return packed;
}

// Build the reset trees of `graph` for the places of `frame`.
static pcrs::Stats distribute(hhds::Graph& graph, const physical::Floorplan& frame, const ph::Technology& tech, const Options& options,
                              const pcrs::Urgent& urgent, std::map<std::string, std::string>* owners, pcrs::Centers* centers) {
  const auto& cells = options.technology().cells;
  const auto rc = options.signal_wire(tech);
  pcrs::Stage_ties stage_ties;
  if (cells.dffs.empty() && !frame.rows.empty()) {
    const auto ties = find_tie_cells(options, tech, frame.rows.front().site);
    for (size_t i = 0; i < ties.size(); ++i) {
      if (ties[i]) {
        stage_ties[i] = {constant_cell_io(*graph.get_io()->get_library(), ties[i]->cell.name, &ties[i]->cell), ties[i]->output};
      }
    }
  }
  return pcrs::distribute_resets(graph, tech, cells,
                                 {.fanout = options.reset_fanout,
                                  .depth = options.pcrs_depth.get(),
                                  .seed = &frame,
                                  .no_gp = false,
                                  .wire_ff_per_unit = std::max(rc.horizontal_c, rc.vertical_c) / tech.dbu,
                                  .minted_owners = owners,
                                  .minted_centers = centers,
                                  .stage_ties = &stage_ties,
                                  .route_layers = options.legroute_options.route_layers,
                                  .urgent = urgent,
                                  .models = options.technology().clock_library().get()});
}

pcrs::Centers regroup_resets(hhds::Graph& edited, const Result& placed, const Options& options, const pcrs::Urgent& urgent) {
  pcrs::Centers centers;
  if (!pcrs_in_placement(options) || !options.pcrs_depth) {
    return centers;
  }
  const auto& tech = options.technology().lef;
  distribute(edited, placed.floorplan, tech, options, urgent, nullptr, &centers);
  for (auto node : edited.body().nodes()) {
    const auto center = centers.find(std::string(node.get_name()));
    if (center == centers.end()) {
      continue;
    }
    const auto& macro = tech.macros.at(std::string(node.get_subnode_io()->get_name()));
    const auto width = std::llround(macro.width * tech.dbu), height = std::llround(macro.height * tech.dbu);
    Ann_place seed(std::llround(center->second.first) - width / 2, std::llround(center->second.second) - height / 2, width, height);
    seed.status = Status::PLACED;
    node.attr(attrs::place).set(seed);
  }
  return centers;
}

void realize_reset_distribution(Result& placed, const Options& options) {
  if (!placed.stable_global_route || !pcrs_active(options) || !options.reset_fanout) {
    return;
  }
  auto& frame = placed.floorplan;
  auto tech = options.technology().lef;
  // PCRS may retire the upstream reset logic. Keep the accepted frame and graph together until the distribution is rebound.
  auto library = std::make_shared<hhds::GraphLibrary>();
  auto graph = copy_with_callees(*library, *placed.graph);
  if (!graph) {
    throw std::runtime_error("cannot clone the accepted graph for reset distribution");
  }
  const auto reset_memories = memory_proxies(*graph, tech, options.liberty, options.legroute_options.route_layers);
  std::map<std::string, std::string> owners;
  auto stats = distribute(*graph, frame, tech, options, {}, &owners, nullptr);
  placed.pcrs_stats = std::make_shared<const pcrs::Stats>(stats);
  if (!stats.networks) {
    return;
  }
  const auto before = frame;
  std::map<Name, Ann_place> poses;
  std::map<Name, Name> masters;
  for (const auto& cell : frame.components) {
    poses.emplace(cell.name, cell.place);
    masters.emplace(cell.name, cell.macro);
  }
  std::map<Name, Node> nodes;
  for (auto node : graph->body().nodes()) {
    if (auto io = node.get_subnode_io()) {
      nodes.emplace(Name(node.get_name()), node);
    }
  }
  std::set<Name> retired;
  for (auto n : placed.graph->body().nodes()) {
    if (n.get_subnode_io() && !nodes.contains(Name(n.get_name()))) {
      retired.emplace(n.get_name());
    }
  }
  std::erase_if(frame.components, [&](const auto& cell) { return owners.contains(cell.name.str()) || retired.contains(cell.name); });
  const size_t first_new = frame.components.size();
  for (const auto& [name, owner] : owners) {
    if (!nodes.contains(name)) {
      continue;
    }
    const auto& n = nodes.at(name);
    const auto master = std::string(n.get_subnode_io()->get_name());
    const auto& m = tech.macros.at(master);
    auto anchor = owner;
    for (size_t depth = 0; !poses.contains(anchor) && owners.contains(anchor) && depth < owners.size(); ++depth) {
      anchor = owners.at(anchor);
    }
    const auto w = std::llround(m.width * frame.dbu), h = std::llround(m.height * frame.dbu);
    int64_t x = frame.die.xl + (frame.die.xh - frame.die.xl - w) / 2, y = frame.die.yl + (frame.die.yh - frame.die.yl - h) / 2;
    if (const auto it = poses.find(anchor); it != poses.end()) {
      x = it->second.x + (it->second.width - w) / 2;
      y = it->second.y + (it->second.height - h) / 2;
    }
    Ann_place pose(x, y, w, h);
    pose.status = Ann_place::Status::PLACED;
    n.attr(attrs::place).set(pose);
    frame.components.push_back({name, master, pose});
    poses.insert_or_assign(name, pose);
    masters.insert_or_assign(name, master);
    for (const auto& [pin, port] : m.pins) {
      if (port.use != "POWER" && port.use != "GROUND") {
        continue;
      }
      for (auto& supply : frame.special_nets) {
        if (supply.use != port.use) {
          continue;
        }
        if (std::ranges::none_of(supply.connections, [&](const auto& conn) { return conn.instance == "*" && conn.pin == pin; })) {
          supply.connections.push_back({name, pin});
        }
        break;
      }
    }
  }
  if (options.legroute_options.exclusions_block_routing) {
    for (const auto i : project_chunk_wishes(tech, frame, first_new)) {
      const auto& c = frame.components[i];
      nodes.at(c.name).attr(attrs::place).set(c.place);
    }
  }
  const auto packed = anchor_late_multirow_cells(tech, placed, options, first_new);
  for (const auto& anchor : packed.anchors) {
    const auto& moved = frame.components[anchor.component];
    auto& node = nodes.at(moved.name);
    if (masters.at(moved.name) != moved.macro) {
      change_custom_declaration(node, moved.macro.str());
      masters.at(moved.name) = moved.macro;
    }
    node.attr(attrs::place).set(moved.place);
  }
  for (auto& supply : frame.special_nets) {
    std::erase_if(supply.connections, [&](const auto& pin) { return retired.contains(pin.instance); });
  }
  std::set<size_t> retired_driver_nets;
  std::set<Name> terminals_in, net_names;
  for (const auto& t : frame.terminals) {
    if (t.direction == "INPUT") {
      terminals_in.insert(t.name);
    }
  }
  std::map<Pin_label, size_t> old_sink, by_source;
  for (size_t i = 0; i < frame.nets.size(); ++i) {
    auto& net = frame.nets[i];
    net_names.insert(net.name);
    for (const auto& c : net.connections) {
      const bool output = c.instance == "PIN" ? terminals_in.contains(c.pin) : tech.macros.at(masters.at(c.instance)).pins.at(c.pin).direction == "OUTPUT";
      if (output && retired.contains(c.instance)) {
        retired_driver_nets.insert(i);
      }
      (output ? by_source : old_sink).emplace(Pin_label(c.instance, c.pin), i);
    }
    std::erase_if(net.connections, [&](const auto& c) { return retired.contains(c.instance); });
  }
  Resolver resolver(tech, reset_memories, options.unknown_const_zero);
  std::set<Pin_label> detached;
  const auto bind = [&](const ph::Connection& load, const Pin& pin, unsigned bit) {
    const auto source = resolver.bit(pin, bit);
    if (source.constant >= 0) {
      return;  // the physical tie cell for this sink is already present
    }
    const Pin_label driver(source.instance, source.pin), sink(load.instance, load.pin);
    auto to = by_source.find(driver);
    const auto from = old_sink.find(sink);
    if (from != old_sink.end() && to != by_source.end() && from->second == to->second) {
      return;
    }
    const bool minted = owners.contains(source.instance.str()) || owners.contains(load.instance.str());
    if (!minted && (from == old_sink.end() || !retired_driver_nets.contains(from->second))) {
      return;
    }
    if (to == by_source.end()) {
      std::string name = std::format("__pcrs_net_{}", frame.nets.size());
      while (!net_names.emplace(name).second) {
        name += "_";
      }
      to = by_source.emplace(driver, frame.nets.size()).first;
      ph::Net net;
      net.name = name;
      net.use = "SIGNAL";
      net.connections.push_back({source.instance, source.pin});
      frame.nets.push_back(std::move(net));
    }
    if (from != old_sink.end()) {
      detached.insert(sink);
    }
    auto& net = frame.nets[to->second];
    if (!net.wires.empty()) {
      net.wires.clear();  // a clock with a new pipeline flop needs another landing
    }
    net.connections.push_back(load);
    if (net.use != "CLOCK") {
      placed.late_reset_nets.insert(net.name.str());
    }
  };
  for (const auto& [instance, node] : nodes) {
    if (!masters.contains(instance)) {
      continue;
    }
    const auto& macro = tech.macros.at(masters.at(instance));
    for (const auto& sink : node.inp_sorted_pins()) {
      const auto drivers = sink.get_driver_pins();
      if (drivers.size() != 1) {
        continue;
      }
      const auto pin = pin_name(sink);
      if (macro.pins.contains(pin)) {
        bind({instance, pin}, drivers.front(), 0);
      } else {
        for (unsigned b = 0;; ++b) {
          const auto bit = std::format("{}[{}]", pin, b);
          if (!macro.pins.contains(bit)) {
            break;
          }
          bind({instance, bit}, drivers.front(), b);
        }
      }
    }
  }
  for (const auto& decl : graph->get_io()->get_output_pin_decls()) {
    const auto drivers = graph->get_output_pin(decl.name).get_driver_pins();
    if (drivers.size() != 1) {
      continue;
    }
    for (int bit = 0; bit < std::max(1, int(decl.bits)); ++bit) {
      bind({"PIN", bit_name(decl.name, std::max(1, int(decl.bits)), bit)}, drivers.front(), bit);
    }
  }
  for (const auto& sink : detached) {
    auto& old = frame.nets[old_sink.at(sink)];
    std::erase_if(old.connections, [&](const auto& c) { return Pin_label(c.instance, c.pin) == sink; });
    old.wires.clear();
  }
  std::erase_if(frame.nets, [](const auto& net) { return net.connections.empty(); });
  sync_signal_terminal_nets(frame);
  placed.graph = std::move(graph);
  placed.fp_library = std::move(library);
  refresh_changed_parasitics(placed, before, options);
}
gcell::Hints global_route_hints(const physical::Floorplan& placed, const Options& options, Legroute_plan_report* report, const Timing_feedback& timing) {
  const auto& tech = options.technology().lef;
  auto frame = placed;
  reserve_multirow_anchors(tech, frame, frame.components.size());
  auto lopt = options.legroute_options;
  lopt.capacity_share = legroute_capacity_share(options);
  if (options.channel_refine) {
    lopt.rescue_pops = std::max(lopt.rescue_pops, size_t(options.legroute_rescue_pops));
  }
  // A refreshed plan after clock siting or buffer sizing sees the same
  // available rows as the final placement and the realized-frame check.
  if (!frame.rows.empty()) {
    std::tie(lopt.macro_halo_x_dbu, lopt.macro_halo_y_dbu) = placement_cell_halo(options, tech.sites.at(frame.rows.front().site), frame.dbu);
  }
  if (lopt.keep_edge_capacity) {
    lopt = real_capacity_options(lopt);
  }
  gcell::Hints hints;
  auto plan = legroute_buffer_verdict(tech, frame, timing, lopt, {}, physical::detect_tech_profile(tech), options.legroute_plan.net_pops, &hints);
  if (report) {
    *report = std::move(plan);
  }
  return hints;
}
// When the downstream flow adds the PDN later, reserve the same rails and
// stripes in the gate and in a new verdict after editing the signal trees.
void place_impl::budget_planned_grid(const ph::Technology& tech, const ph::Floorplan& frame, const ph::Tech_profile* profile, Legroute_power& power) {
  if (!profile
      || std::ranges::any_of(frame.special_nets, [](const ph::Net& net) { return (net.use == "POWER" || net.use == "GROUND") && !net.wires.empty(); })) {
    return;
  }
  try {
    const auto planned = plan_power_grid(tech, frame, power_grid_profile(*profile));
    power.obstacles.reserve(power.obstacles.size() + planned.metal.size());
    for (const auto& metal : planned.metal) {
      power.obstacles.push_back({metal.layer, metal.rect});
    }
    power.planned = !planned.metal.empty();
  } catch (const std::exception&) {
    power.obstacles.clear();
    power.planned = false;
  }
}

// The frame and the options of the verdict.
static std::pair<ph::Floorplan, Legroute_options> verdict_input(const ph::Floorplan& placed, const Options& options, const ph::Technology& tech) {
  std::pair input{placed, options.legroute_options};
  auto& [frame, lopt] = input;
  reserve_multirow_anchors(tech, frame, frame.components.size());
  lopt.capacity_share = legroute_capacity_share(options);
  if (options.channel_refine) {
    lopt.rescue_pops = std::max(lopt.rescue_pops, size_t(options.legroute_rescue_pops));
  }
  // the gate's macro halo (place(): macro_halo of the effective halo, on the row site and height)
  const auto rows = row_gaps(tech, frame, "legroute verdict");
  if (!rows.empty()) {
    const auto macro = resolved_macro_halo(options, double(rows.front().height) / tech.dbu);
    const auto [hx, hy] = options.cell_halo.value_or(macro);
    lopt.macro_halo_x_dbu = macro_halo(hx, tech.dbu, rows.front().step);
    lopt.macro_halo_y_dbu = macro_halo(hy, tech.dbu, rows.front().height);
  }
  lopt = real_capacity_options(lopt);
  return input;
}

Legroute_plan_report frame_verdict_plan(const physical::Floorplan& placed, const Options& options) {
  return frame_verdict_plan(placed, options, options.technology().lef);
}

Legroute_plan_report frame_verdict_plan(const physical::Floorplan& placed, const Options& options, const physical::Technology& tech) {
  auto [frame, lopt] = verdict_input(placed, options, tech);
  Legroute_power power;
  const physical::Tech_profile* profile = nullptr;
  try {
    profile = &placement_tech_profile(tech, options);
  } catch (const std::invalid_argument&) {
    // An unregistered technology supplies its routing stack in LEF.
  }
  budget_planned_grid(tech, frame, profile, power);
  if (!profile || !profile->provides(physical::Tech_policy::route)) {
    profile = physical::detect_tech_profile(tech);
  }
  auto report = legroute_plan(tech, frame, timing::Feedback{}, lopt, power, profile, options.legroute_plan.net_pops);
  // (only a caller that plans repeaters gives them a drive)
  lopt.buffer_drive.enforce_local_capacity
      |= legroute_fit_buffers(tech, frame, timing::Feedback{}, lopt, power, profile, options.legroute_plan.net_pops, report);
  legroute_open_margins(tech, frame, timing::Feedback{}, lopt, power, profile, options.legroute_plan.net_pops, report);
  return report;
}

std::optional<Site_room> frame_site_room(const physical::Floorplan& placed, const Options& options, const physical::Technology& tech) {
  if (placed.rows.empty()) {
    return {};
  }
  auto [frame, lopt] = verdict_input(placed, options, tech);
  return Site_room(tech, frame, lopt);
}

std::vector<Row_gaps> frame_open_rows(const physical::Floorplan& placed, const Options& options, const physical::Technology& tech) {
  if (placed.rows.empty()) {
    return {};
  }
  const auto [frame, lopt] = verdict_input(placed, options, tech);
  auto controls = occupancy_controls(options.terminal_legalize_options);
  controls.macro_halo_x_dbu = lopt.macro_halo_x_dbu;
  controls.macro_halo_y_dbu = lopt.macro_halo_y_dbu;
  controls.macro_halos = lopt.macro_halos;
  auto rows = row_occupancy(tech, frame, controls, "open rows", true).rows;
  for (const auto& blockage : frame.blockages) {  // the soft ones too: the global placement left them empty
    for (const auto& rect : blockage.rectangles) {
      reserve_gaps(rows, rect);
    }
  }
  return rows;
}
}  // namespace livehd::placement
