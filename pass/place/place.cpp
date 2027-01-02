// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "absl/strings/str_join.h"
#include "chunk_handoff.hpp"
#include "difficulties.hpp"
#include "io_spacing.hpp"
#include "place_internal.hpp"
#include "rcx_rules.hpp"
#include "synth/ware/layout.hpp"

// The placement of one stage (place_single_frame): frame, seed, DREAMPlace GP, the legroute gate, verdict and repair.
namespace livehd::placement {
namespace place_impl {
// One bit of a bus as its own sized driver: every consumer of a mapped netlist (cgen.verilog, pass.lec) refuses a
// width-0 pin, so a Get_mask minted after bitwidth must carry its width (partition_a's tie remap emitted 0-bit ones).
hhds::Pin_class one_bit_of(hhds::Graph& graph, const hhds::Pin_class& bus, int bit) {
  auto out = graph_util::create_get_mask(graph, bus, bit).get_driver_pin(0);
  graph_util::set_ubits(out, 1);
  return out;
}
}  // namespace place_impl
namespace {
// The routing grid (synth.place.grid.route) consumed by RUDY/RSMT,
// native legalization/detailed placement, terminal bins and SAT route-grid
// bins. The native auxiliary grid: an explicit grid.route, or the configured
// density count when the dynamic density grid would otherwise move it; 0
// follows the density grid in use.
int auxiliary_route_bins(const Options& o) { return o.route_bins ? o.route_bins : o.dynamic_bins ? o.bins : 0; }
}  // namespace
namespace place_impl {
int route_grid_bins(int auxiliary_bins, int density_bins) { return auxiliary_bins ? auxiliary_bins : density_bins; }
}  // namespace place_impl
namespace {
// Microns {x, y}: the halo of a macro, the clear channel between two macros, and the halo two fixed macros keep from each other.
void check_geometry(const ph::Technology&, const ph::Floorplan&, std::pair<double, double> halo, std::pair<double, double> channel,
                    std::pair<double, double> fixed_halo);
void check_geometry(const ph::Technology&, const ph::Floorplan&, const Options&);
}  // namespace
namespace place_impl {
void set_macro_state(metadata::Bundle& out, const std::string& hint_design, const ph::Technology& tech, const ph::Floorplan& fp) {
  // Use exactly the handoff's names, orientations and integer lower-lefts, including when the solver skipped GP.
  std::vector<Macro_pose> poses;
  for (const auto& c : fp.components) {
    if (ph::hard_macro(tech.macros.at(c.macro)) && ph::placement_mask(c, tech) == ph::Placement_mask::none) {
      poses.push_back({c.name.str(), c.macro.str(), ph::orientation_name(c.place.orientation), double(c.place.x) / tech.dbu, double(c.place.y) / tech.dbu});
    }
  }
  out.erase_selected("livehd.placement.state", hint_design);
  out.replace(macro_state(hint_design, poses));
}

void check_fixed_and_macro_legality(const ph::Technology& tech, const ph::Floorplan& fp, const Options& options) {
  auto frame = fp;
  std::erase_if(frame.components, [&](const auto& cell) {
    return tech.macros.at(cell.macro).klass.starts_with("CORE") && cell.place.status != Status::FIXED && cell.place.status != Status::LOCKED;
  });
  check_geometry(tech, frame, options);
}
void require_single_row_cell_legalization(const dp::Design& design, std::string_view stage) {
  for (int i = 0; i < design.num_movable; ++i) {
    if ((design.node_macro.empty() || !design.node_macro[i]) && std::abs(design.node_size_y[i] - design.layout.row_height) > 1e-6) {
      throw std::invalid_argument(std::format("Abacus in the {} stage requires single-row movable cells (found a multi-row or fractional-height cell)", stage));
    }
  }
}
}  // namespace place_impl
namespace {
std::string memory_proxy_lef(const std::map<uint64_t, std::string>& memories, const ph::Technology& tech) {
  if (memories.empty()) {
    return {};
  }
  std::ostringstream lef;
  lef << "VERSION 5.8 ;\nBUSBITCHARS \"[]\" ;\nDIVIDERCHAR \"/\" ;\n";
  lef.precision(12);
  std::set<std::string_view> emitted;
  for (const auto& [id, name] : memories) {
    (void)id;
    if (!emitted.insert(name).second) {
      continue;
    }
    const auto& macro = tech.macros.at(name);
    lef << "MACRO " << name << "\n CLASS BLOCK ;\n ORIGIN 0 0 ;\n SIZE " << macro.width << " BY " << macro.height << " ;\n";
    for (const auto& [pin_label, pin] : macro.pins) {
      lef << " PIN " << pin_label << "\n  DIRECTION " << pin.direction << " ;\n  USE SIGNAL ;\n  PORT\n";
      for (const auto& shape : pin.shapes) {
        const auto& r = shape.rect;
        lef << "   LAYER " << shape.layer << " ;\n   RECT " << r.xl << ' ' << r.yl << ' ' << r.xh << ' ' << r.yh << " ;\n";
      }
      lef << "  END\n END " << pin_label << "\n";
    }
    lef << "END " << name << "\n";
  }
  lef << "END LIBRARY\n";
  return lef.str();
}
void disambiguate_physical_instances(hhds::Graph& graph) {
  absl::flat_hash_set<std::string> ports;
  for (const auto& [declaration, is_input] : graph.get_io()->decls_in_port_order()) {
    ports.emplace(declaration->name);
  }
  std::vector<Node> conflicts;
  for (auto node : graph.body().nodes()) {
    const auto op = gu::type_op_of(node);
    if (ports.contains(node.get_name()) && (node.get_subnode_io() || op == Ntype_op::Memory || op == Ntype_op::Flop)) {
      conflicts.push_back(node);
    }
  }
  if (conflicts.empty()) {
    return;
  }
  auto used = std::move(ports);
  for (auto node : graph.body().nodes()) {
    if (!node.get_name().empty()) {
      used.emplace(node.get_name());
    }
  }
  for (auto node : conflicts) {
    auto name = std::format("{}__inst", node.get_name());
    while (!used.insert(name).second) {
      name += '_';
    }
    node.set_name(name);
  }
}

void restore_fixed_output_names(hhds::Graph& graph, const std::map<std::string, std::string>& names) {
  // The timing seed and final frame can visit the same flattened netlist.
  // Accept an already restored name, but never overwrite an existing cell.
  absl::flat_hash_map<std::string, unsigned> used;
  std::map<std::string, Node> sources;
  for (const auto& [decl, input] : graph.get_io()->decls_in_port_order()) {
    used[std::string(decl->name)] = 2;  // a port cannot be the restored instance
  }
  for (auto node : graph.body().nodes()) {
    if (node.get_name().empty() || !node.get_subnode_io()) {
      continue;
    }
    const std::string name(node.get_name());
    ++used[name];
    if (names.contains(name) && !sources.emplace(name, node).second) {
      throw std::invalid_argument("ambiguous mapped flop for fixed output: " + name);
    }
  }
  for (const auto& [mapped, fixed] : names) {
    auto it = sources.find(mapped);
    if (it == sources.end() && used[fixed] == 1) {
      continue;
    }
    if (it == sources.end() || used[fixed] != 0) {
      throw std::invalid_argument(std::format("missing or conflicting fixed output: {} -> {}", mapped, fixed));
    }
    it->second.set_name(fixed);
  }
}

// Fully assigned combinational Verilog regs can retain a Latch declaration
// after mapping. Like cgen's always_comb emission, an always-open latch with
// no reset is just its data value. Normalize only the private physical graph.
void remove_transparent_latches(hhds::Graph& graph) {
  std::vector<Node> aliases;
  for (auto node : graph.body().nodes()) {
    if (gu::type_op_of(node) != Ntype_op::Latch || !gu::get_driver_of_sink_name(node, "reset_pin").is_invalid()
        || !gu::get_driver_of_sink_name(node, "clock_pin").is_invalid()) {
      continue;
    }
    const auto enable = gu::get_driver_of_sink_name(node, "enable");
    if (!enable.is_invalid()) {
      const auto polarity = gu::get_driver_of_sink_name(node, "posclk");
      if (!enable.is_const() || gu::const_of(enable).has_unknowns() || (!polarity.is_invalid() && !polarity.is_const())
          || (polarity.is_const() && gu::const_of(polarity).has_unknowns())) {
        continue;
      }
      const bool active_low = polarity.is_known_false();
      if (active_low != gu::const_of(enable).is_known_zero()) {
        continue;
      }
    }
    const auto din = gu::get_driver_of_sink_name(node, "din");
    const auto q = node.try_get_driver_pin(0);
    if (!din.is_invalid() && !q.is_invalid() && din != q && gu::bits_of(din) == gu::bits_of(q)) {
      aliases.push_back(node);
    }
  }
  for (auto node : aliases) {
    const auto din = gu::get_driver_of_sink_name(node, "din");
    const auto q = node.get_driver_pin(0);
    if (din == q) {
      throw std::runtime_error("cycle in always-transparent latch aliases");
    }
    std::vector<Pin> sinks;
    for (const auto& edge : q.out_edges()) {
      sinks.push_back(edge.sink);
    }
    gu::carry_signal_roles(q, din);
    for (auto sink : sinks) {
      sink.del_sink(q);
      sink.connect_driver(din);
    }
    node.del_node();
  }
}
}  // namespace
namespace place_impl {
uint64_t hash_text(std::string_view text, uint64_t hash) { return hash_util::fnv1a64(text, hash); }
// legroute's capacity share: an explicit (0,1] value, or auto (<= 0) the same derate FastRoute applies
// (1 - route_layer_adjustment), so the plan's overflow is measured against what global routing will admit
double legroute_capacity_share(const Options& o) {
  const double share = o.legroute_options.capacity_share;
  return share > 0 ? share : std::clamp(1 - o.route_layer_adjustment, 0.05, 1.0);
}
std::string file_text(const std::string& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    throw std::runtime_error("cannot read " + path);
  }
  return {std::istreambuf_iterator<char>(input), {}};
}
// hash_text of the whole file, part by part: the frame of a large design has hundreds of megabytes.
static uint64_t hash_file(const std::string& path, uint64_t hash) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    throw std::runtime_error("cannot read " + path);
  }
  std::vector<char> part(size_t{1} << 16);
  while (input.read(part.data(), std::ssize(part)) || input.gcount() > 0) {
    hash = hash_text({part.data(), size_t(input.gcount())}, hash);
  }
  return hash;
}
}  // namespace place_impl
namespace {
// Macro channel in DBU: explicit microns round up to the manufacturing grid only, never to sites or rows.
int64_t channel_grid(const ph::Technology& tech) { return std::max<int64_t>(1, ph::manufacturing_grid_dbu(tech, tech.dbu).value_or(1)); }
int64_t channel_dbu(double microns, const ph::Technology& tech) {
  const auto grid = channel_grid(tech);
  const double value = std::ceil(microns * tech.dbu / grid - 1e-9) * grid;
  if (!std::isfinite(microns) || microns < 0 || !std::isfinite(value) || value > static_cast<double>(std::numeric_limits<int64_t>::max() / 4)) {
    throw std::invalid_argument("invalid macro channel");
  }
  return static_cast<int64_t>(value);
}
// A layer's minimum metal spacing: plain SPACING, or the narrowest/shortest SPACINGTABLE entry.
double layer_min_spacing(const ph::Layer& layer) {
  double best = std::numeric_limits<double>::infinity();
  for (const auto& rule : layer.rules.spacing) {
    if (!rule.range && !rule.eol && !rule.wrong_direction && rule.distance > 0) {
      best = std::min(best, rule.distance);
    }
  }
  for (const auto& table : layer.rules.parallel) {
    if (table.plain() && !table.spacing.empty() && !table.spacing.front().empty() && table.spacing.front().front() > 0) {
      best = std::min(best, table.spacing.front().front());
    }
  }
  for (const auto& table : layer.rules.two_widths) {
    if (table.plain()) {
      best = std::min(best, table.spacing(layer.width, layer.width, 0));
    }
  }
  return std::isfinite(best) ? best : 0;
}
// The power-grid strategy macro.pdn follows: the named native power-grid profile, else the one the LEF matches;
// nullptr when macro.pdn is off or no registered strategy applies.
const ph::Pg_strategy* macro_pdn_strategy(const ph::Technology& tech, const Options& options) {
  if (options.macro_pdn != "auto" && options.macro_pdn != "align" && options.macro_pdn != "gap" && options.macro_pdn != "off") {
    throw std::invalid_argument("macro.pdn must be auto, align, gap or off: " + options.macro_pdn);
  }
  if (options.macro_pdn == "off") {
    return nullptr;
  }
  return options.tuned_pg ? options.tuned_pg.get() : pg_macro_strategy(tech, options.pg);
}
// The level macro.pdn requests: auto starts at gap (and may degrade, see View::pdn_ladder); gap/align are strict.
Pg_macro_level requested_pdn_level(const Options& options) {
  return options.macro_pdn == "off" ? Pg_macro_level::off : options.macro_pdn == "align" ? Pg_macro_level::align : Pg_macro_level::gap;
}
template <class Masters>
std::optional<Pg_macro_rules> macro_pdn_rules(const ph::Technology& tech, const Masters& masters, const Options& options) {
  const auto* pg = macro_pdn_strategy(tech, options);
  if (!pg) {
    return std::nullopt;
  }
  return pg_macro_rules(tech, *pg, std::set<std::string>(masters.begin(), masters.end()));
}
// The metal-spacing channel {x, y} in DBU: explicit macro.channel, else auto keeps two macro obstructions DRC-clean:
// the largest minimum spacing over the routing layers the macros obstruct (one isotropic value), at least one
// manufacturing grid, so two macros never abut.
template <class Masters>
std::pair<int64_t, int64_t> macro_metal_channel(const ph::Technology& tech, const Masters& masters, const Options& options) {
  if (options.macro_channel) {
    return {channel_dbu(options.macro_channel->first, tech), channel_dbu(options.macro_channel->second, tech)};
  }
  double spacing = 0;
  for (const auto& name : masters) {
    const auto& macro = tech.macros.at(name);
    if (!ph::hard_macro(macro)) {
      continue;
    }
    auto unqualified = macro.blocked_layers;
    for (const auto& shape : macro.obstructions) {
      unqualified.erase(shape.layer);
    }
    for (const auto& shape : macro.obstructions) {
      const auto found = tech.layers.find(shape.layer);
      if (found == tech.layers.end()) {
        continue;
      }
      const auto& rule = shape.obstruction_rule;
      if (rule.kind == ph::Obstruction_rule::spacing) {
        spacing = std::max(spacing, rule.microns);
        continue;
      }
      unqualified.insert(shape.layer);
      if (rule.kind == ph::Obstruction_rule::design_rule_width) {
        const auto& rules = found->second.rules;
        for (const auto& entry : rules.spacing) {
          if (entry.range && rule.microns >= (*entry.range)[0] && rule.microns <= (*entry.range)[1]) {
            spacing = std::max(spacing, entry.distance);
          }
        }
        for (const auto& table : rules.two_widths) {
          if (!table.wrong_direction) {
            spacing = std::max(spacing, table.spacing(rule.microns, found->second.width, std::numeric_limits<double>::infinity()));
          }
        }
        for (const auto& table : rules.parallel) {
          for (size_t i = 0; !table.wrong_direction && i < table.widths.size() && i < table.spacing.size(); ++i) {
            if (table.widths[i] <= rule.microns && !table.spacing[i].empty()) {
              spacing = std::max(spacing, *std::max_element(table.spacing[i].begin(), table.spacing[i].end()));
            }
          }
        }
      }
    }
    for (const auto& layer : unqualified) {
      if (const auto found = tech.layers.find(layer); found != tech.layers.end()) {
        spacing = std::max(spacing, layer_min_spacing(found->second));
      }
    }
  }
  const auto value = std::max(channel_grid(tech), channel_dbu(spacing, tech));
  return {value, value};
}
// Macro channel {x, y} in DBU at a macro.pdn level: the metal-spacing channel, raised per axis to the power-grid
// requirement of that level (off: the metal-spacing channel alone).
std::pair<int64_t, int64_t> macro_channel_at(const ph::Technology& tech, std::pair<int64_t, int64_t> metal, const std::optional<Pg_macro_rules>& rules,
                                             Pg_macro_level level) {
  if (rules && level != Pg_macro_level::off) {
    metal.first = std::max(metal.first, channel_dbu(pg_macro_requirement(rules->gap[0], level), tech));
    metal.second = std::max(metal.second, channel_dbu(pg_macro_requirement(rules->gap[1], level), tech));
  }
  return metal;
}
// Resolved macro channel {x, y} in DBU for the given masters at the requested level (README "Power-grid aware macro
// spacing").
template <class Masters>
std::pair<int64_t, int64_t> macro_channel(const ph::Technology& tech, const Masters& masters, const Options& options) {
  return macro_channel_at(tech, macro_metal_channel(tech, masters, options), macro_pdn_rules(tech, masters, options), requested_pdn_level(options));
}
// The channel a legality check requires. Explicit macro.pdn=gap|align is a hard rule. auto is a placement target that
// degrades when the macros cannot be legalized with it, so only the metal-spacing channel is mandatory.
template <class Masters>
std::pair<int64_t, int64_t> macro_legality_channel(const ph::Technology& tech, const Masters& masters, const Options& options) {
  return options.macro_pdn == "auto" ? macro_metal_channel(tech, masters, options) : macro_channel(tech, masters, options);
}
std::set<std::string> component_masters(const ph::Floorplan& fp) {
  std::set<std::string> masters;
  for (const auto& c : fp.components) {
    masters.insert(c.macro);
  }
  return masters;
}
}  // namespace
namespace place_impl {
std::pair<double, double> effective_halo(const Options& options) {
  return options.cell_stage && options.cell_halo && !options.timing_seed && !options.retain_placement ? *options.cell_halo
                                                                                                      : std::pair{options.halo_x, options.halo_y};
}
std::pair<double, double> effective_halo(const Options& options, std::pair<double, double> macro_halo) {
  return options.cell_stage && options.cell_halo && !options.timing_seed && !options.retain_placement ? *options.cell_halo : macro_halo;
}
namespace {
void validate_cell_halo(const std::optional<std::pair<double, double>>& cell_halo, double halo_x, double halo_y) {
  if (cell_halo && (!std::isfinite(cell_halo->first) || !std::isfinite(cell_halo->second) || cell_halo->first < 0 || cell_halo->second < 0)) {
    throw std::invalid_argument("cell halo must be finite and nonnegative");
  }
  if (cell_halo && ((halo_x >= 0 && cell_halo->first > halo_x) || (halo_y >= 0 && cell_halo->second > halo_y))) {
    throw std::invalid_argument("cell halo cannot exceed macro halo on either axis");
  }
}
}  // namespace
void validate_cell_halo(const Options& options) { validate_cell_halo(options.cell_halo, options.halo_x, options.halo_y); }
std::pair<double, double> resolved_macro_halo(const Options& options, double row_height) {
  auto halo = std::pair{options.halo_x, options.halo_y};
  if (halo.first == -1 || halo.second == -1) {
    if (!std::isfinite(row_height) || row_height <= 0) {
      throw std::invalid_argument("automatic macro halo requires a positive placement-row height");
    }
    if (halo.first == -1) {
      halo.first = 10 * row_height;
    }
    if (halo.second == -1) {
      halo.second = 10 * row_height;
    }
  }
  validate_cell_halo(options.cell_halo, halo.first, halo.second);
  return halo;
}
void resolve_macro_halo_in_place(Options& options, double row_height) {
  const auto halo = resolved_macro_halo(options, row_height);
  options.automatic_halo.first |= options.halo_x == -1;
  options.automatic_halo.second |= options.halo_y == -1;
  std::tie(options.halo_x, options.halo_y) = halo;
}
Options resolve_macro_halo(const Options& options, double row_height) {
  auto resolved = options;
  resolve_macro_halo_in_place(resolved, row_height);
  return resolved;
}
}  // namespace place_impl
namespace {
// The part of a halo that two fixed macros keep from each other: see Options::automatic_halo.
std::pair<double, double> requested_halo(const Options& options, std::pair<double, double> halo) {
  return {options.automatic_halo.first || options.halo_x == -1 ? 0 : halo.first, options.automatic_halo.second || options.halo_y == -1 ? 0 : halo.second};
}
// halo: the resolved macro halo {x, y} of options.
void check_macro_halo(const ph::Technology& tech, const ph::Floorplan& fp, const Options& options, std::pair<double, double> halo) {
  if (!options.cell_stage || !options.cell_halo || options.timing_seed || options.retain_placement) {
    return;
  }
  ph::Floorplan macros;
  macros.die = fp.die;
  macros.dbu = fp.dbu;
  macros.rows = fp.rows;
  for (const auto& c : fp.components) {
    if (ph::hard_macro(tech.macros.at(c.macro))) {
      macros.components.push_back(c);
    }
  }
  for (const auto& c : macros.components) {
    if (c.place.status != Status::FIXED && c.place.status != Status::LOCKED) {
      throw std::invalid_argument("cell halo requires a fixed macro frame: " + c.name);
    }
  }
  const auto [cx, cy] = macro_legality_channel(tech, component_masters(macros), options);
  check_geometry(tech, macros, halo, {double(cx) / tech.dbu, double(cy) / tech.dbu}, requested_halo(options, halo));
}
void check_macro_halo(const ph::Technology& tech, const ph::Floorplan& fp, const Options& options) {
  check_macro_halo(tech, fp, options, {options.halo_x, options.halo_y});
}
}  // namespace
namespace place_impl {
int64_t macro_halo(double microns, int64_t dbu, int64_t pitch) {
  const double value = std::ceil(microns * dbu / pitch - 1e-9) * pitch;
  if (!std::isfinite(microns) || microns < 0 || !std::isfinite(value) || value > static_cast<double>(std::numeric_limits<int64_t>::max() / 4)) {
    throw std::invalid_argument("invalid macro halo or coordinate range");
  }
  return static_cast<int64_t>(value);
}
// Process policy for these options: an enabled native power grid names the
// technology profile explicitly; otherwise it is detected from the LEF.
// The power grid's metal as legroute obstacles: the grid depends on rows, macros and taps, not on cell positions,
// so building it on the legalization frame gives the exact rails, stripes and via-stack landings of the handoff grid.
// Taps, the native grid and handoff IO layers are power-grid policy; SAT route
// vias also need the routing policy.
const ph::Tech_profile& placement_tech_profile(const ph::Technology& tech, const Options& options) {
  const bool pg = options.pg != "none" && options.pg != "off";
  return ph::resolve_tech_profile(tech, pg ? std::string_view(options.pg) : std::string_view("auto"),
                                  options.satlegalize_route_vias ? ph::Tech_policy::route : ph::Tech_policy::power_grid);
}
}  // namespace place_impl
namespace {
std::string environment_key(const Options& o, const ph::Technology& tech) {
  uint64_t h = kPlaceSalt;
  h = hash_text(std::to_string(o.technology().content_hash), h);
  if (!o.floorplan.empty()) {
    h = hash_file(o.floorplan, h);
  }
  for (const auto& [mapped, fixed] : o.fixed_output_names) {
    h = hash_text(std::format("fixed-output:{}:{}:{}:{}", mapped.size(), mapped, fixed.size(), fixed), h);
  }
  h = hash_text("placement-mask-semantics-v2", h);
  const auto mutations = o.mutation_policy();
  if (o.legroute_pre_growth) {
    h = hash_text("legroute-pre-growth-v1", h);
  }
  if (o.virtual_buffers || o.buffers_after_gr || o.plan_global_buffers) {
    h = hash_text(std::format("virtual-fanout:{}:{}", o.virtual_buffer_fanout, o.pair_virtual_buffers), h);
    for (const auto& [region, cap] : o.region_fanout) {
      h = hash_text(std::format("region-fanout:{}:{}", region, cap), h);
    }
  }
  if (o.hold_buffers && !o.buffers_after_gr) {
    h = hash_text("buffers:hold", h);
  } else if (o.virtual_repeater_model && !o.buffers_after_gr) {
    h = hash_text("buffers:expand", h);  // timed as trees up to the expansion after GP
  }
  if (o.buffers_after_gr) {
    h = hash_text(o.realizing_buffers ? "buffers:realize" : "buffers:prepare", h);
    if (o.legroute_options.history) {
      for (const auto& [name, n] : o.legroute_options.history->buffers) {
        h = hash_text(std::format("buffer:{}:{}", name, n), h);
      }
      for (const auto& [name, xy] : o.legroute_options.history->flop_targets) {
        h = hash_text(std::format("flop:{}:{}:{}", name, xy.first, xy.second), h);
      }
      for (const auto& [tile, n] : o.legroute_options.history->cuts) {
        h = hash_text(std::format("cut:{}:{}", tile, n), h);
      }
      for (auto coordinate : o.legroute_options.history->grid) {
        h = hash_text(std::to_string(coordinate), h);
      }
    }
    if (o.reset_after_gr) {
      h = hash_text(o.clock_after_gr ? "reset-before-late-cts-v2" : "reset-after-gr-v1", h);
    }
    if (o.clock_after_gr) {
      h = hash_text("clock-after-gr-v1", h);
    }
    if (o.plan_global_buffers) {
      h = hash_text(o.alternate_buffer_trees ? "global-buffer-plan-available-forks-v4" : "global-buffer-plan-routed-tree-v2", h);
      if (o.critical_buffer_sinks) {
        h = hash_text("global-buffer-plan-critical-sinks-v2", h);
      }
      if (o.timed_buffer_trees) {
        h = hash_text("global-buffer-plan-timed-trees-v2", h);
      }
    }
    if (o.virtual_repeater_model) {
      h = hash_text("virtual-repeaters", h);
      if (o.plan_global_buffers && o.virtual_planned_strengths) {
        h = hash_text("virtual-planned-strengths-v1", h);
      }
    }
  }
  if (mutations.no_resynthesis || mutations.no_sizing || mutations.no_buffer_edits) {
    h = hash_text(std::format("mutation-policy:{}:{}:{}", mutations.no_resynthesis, mutations.no_sizing, mutations.no_buffer_edits), h);
  }
  h = hash_text(std::format("rc_pessimism:{}", o.rc_pessimism), h);
  if (o.rcx_rules && o.rcx_rules->signal) {
    Wire_rc wire;
    o.rcx_rules->calibrate(wire);
    h = hash_text(std::format("signal_wire:{}:{}:{}:{}", wire.horizontal_c, wire.access.landing_ff, wire.access.stack_ohm, wire.access.turn_ohm), h);
  }
  if (!o.tech_rc_file.empty()) {
    h = hash_file(o.tech_rc_file, h);
  }
  if (!o.tracks_file.empty()) {
    h = hash_file(o.tracks_file, h);
  }
  if (o.requested_utilization > o.utilization) {
    h = hash_text(std::format("requested_utilization:{}", o.requested_utilization), h);
  }
  if (o.area_search) {
    h = hash_text("macro_occupancy_v1", h);
  }
  h = hash_text(
      std::format("{}:{}:{}:{}:{}:{}:{}:{}:{}:{}", o.utilization, o.aspect, o.density, o.full, o.iterations, o.bins, o.threads, tech.dbu, o.halo_x, o.halo_y),
      h);
  if (o.core_margin != -1) {
    h = hash_text(std::format("core-margin:{}", o.core_margin), h);
  }
  if (o.channel_refine) {
    h = hash_text("channel-refine-v1", h);
  }
  if (o.cell_halo) {
    h = hash_text(std::format("cell-halo:{}:{}:{}", o.cell_halo->first, o.cell_halo->second, o.cell_stage), h);
    for (const auto& [name, p] : o.legroute_options.macro_halos) {
      h = hash_text(std::format("halo:{}:{}:{}:{}:{}", name, p.left, p.bottom, p.right, p.top), h);
    }
  }
  h = hash_text(
      o.macro_channel ? std::format("macro-channel:{}:{}", o.macro_channel->first, o.macro_channel->second) : std::string("macro-channel:auto-min-spacing"), h);
  if (o.macro_pdn != "off") {
    h = hash_text(std::format("macro-pdn-v1:{}:{}", o.macro_pdn,
                              o.macro_pdn_origin ? std::format("{}:{}", o.macro_pdn_origin->first, o.macro_pdn_origin->second) : std::string("core")),
                  h);
  }
  if (o.macro_edge_snap) {
    h = hash_text(std::format("macro-edge-snap-v2:{}:{}", o.macro_edge_snap->first, o.macro_edge_snap->second), h);
  }
  if (o.macro_slivers) {
    h = hash_text("macro-slivers:v1", h);
  }
  if (o.fixed_macro_off_track) {
    h = hash_text("macro-fixed-access:any", h);
  }
  h = hash_text(std::format("macro-row-strip:v2:{}", o.macro_row_strip), h);
  if (o.macro_refine_rounds) {
    h = hash_text(std::format("macro-refine:{}:{}", o.macro_refine_rounds, o.macro_refine_iterations), h);
  }
  if (o.macro_untangle_rounds) {
    h = hash_text(std::format("macro-untangle:{}:{}:{}", o.macro_untangle_rounds, o.macro_untangle_tile_rows, o.macro_untangle_iterations), h);
  }
  if (!o.macro_start_swap.first.empty()) {
    h = hash_text(std::format("macro-start-swap:{}:{}", o.macro_start_swap.first, o.macro_start_swap.second), h);
  }
  h = hash_text("macro-chunk-fence:v1", h);  // movable macros stay in their chunks (GUI moves re-home them)
  if (o.macro_dead_space && o.macro_dead_space->collapse) {
    const auto& d = *o.macro_dead_space;
    h = hash_text(std::format("macro-dead-space:{}:{}:{}:{}:{}:{}:{}", d.narrow_um, d.pocket_fraction, d.island_cells, d.hpwl_total, d.hpwl_move, d.max_moves,
                              d.max_cells_axis),
                  h);
  }
  if (o.macro_anchor.enabled) {
    const auto& a = o.macro_anchor;
    std::string milestones;
    for (double m : a.milestones) {
      milestones += std::format("{},", m);
    }
    h = hash_text(
        std::format("macro-anchor-v2:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}", a.weight, a.start_overflow, milestones, a.refresh_interval, a.ramp, a.gate,
                    a.stable_fraction, a.stable_distance, a.max_refreshes, a.settle, a.swaps, a.swap_tolerance, a.swap_neighbors, a.swap_lock, tech.dbu),
        h);
    h = hash_text(std::format("macro-anchor-inflate:{}:{}:{}:{}", a.inflate, a.final_weight, a.swap_jump, a.dead_space_refreshes), h);
    if (a.select != "all" || a.spring_length > 0 || a.target_hysteresis > 0 || a.final_targets || !a.edge_chain) {
      h = hash_text(std::format("macro-anchor-select:{}:{}:{}:{}:{}:{}:{}:{}:{}", a.select, a.edge_chain, a.final_targets, a.edge_weight, a.random_weight,
                                a.random_fraction, a.edge_gate, a.spring_length, a.target_hysteresis),
                    h);
    }
  }
  if (o.macro_affinity.enabled) {
    const auto& a = o.macro_affinity;
    h = hash_text(std::format("macro-affinity-v1:{}:{}:{}:{}:{}:{}:{}:{}", a.weight, a.max_share, a.max_stages, a.max_hops, a.stage_decay, a.max_fanout,
                              a.bit_cap, a.max_visits),
                  h);
  }
  h = hash_text(o.macro_mode, h);
  if (o.macro_magnet.enabled) {
    const auto& m = o.macro_magnet;
    h = hash_text(std::format("macro-magnet-v7-convergence-continuation:{}:{}:{}:{}:{}:{}:{}:{}", m.settle_window, m.settle_displacement, m.max_gap,
                              m.density_fraction, m.max_per_round, m.max_rounds, m.start_displacement, m.before_snap),
                  h);
  }

  h = hash_text("prects-controls:" + o.control_ports, h);
  for (const auto& [master, pins] : o.macro_clock_pins) {  // none without macros
    for (const auto& pin : pins) {
      h = hash_text(std::format("macro-clock-pin:{}:{}:{}:{}", master.size(), master, pin.size(), pin), h);
    }
  }
  if (o.reset_fanout) {
    // v2: every reset net (Liberty clear/preset pins, synthesis reset roles).
    h = hash_text(std::format("reset-fanout-v3:{}", o.reset_fanout), h);
  }
  if (o.floorplan.empty() && o.die.empty() && o.core.empty()) {
    h = hash_text("generated-frame-v2", h);
  }
  if (!o.die.empty() || !o.core.empty()) {
    h = hash_text("fixed-frame", h);
    for (const auto v : o.die) {
      h = hash_text(std::format(":d{}", v), h);
    }
    for (const auto v : o.core) {
      h = hash_text(std::format(":c{}", v), h);
    }
  }
  if (o.timing_max_weight != 2 || o.timing_min_weight != .5 || o.timing_smoothing != .5) {
    h = hash_text(std::format("timing-rank-weights:{}:{}:{}", o.timing_min_weight, o.timing_max_weight, o.timing_smoothing), h);
  }
  // Always part of the identity: the slack-relative weights replaced the rank weights as the default.
  for (const auto& name : o.clock_tree_cells) {
    h = hash_text("clock-cell:" + name, h);
  }
  if (o.clock_unmarked_cells) {  // absent when off
    h = hash_text("clock-unmarked-cells", h);
  }
  if (o.local_sizing) {
    h = hash_text("local-sizing-v1", h);
  }
  if (o.clock_tree) {
    if (o.clock_tree_nets) {
      h = hash_text("mapped-clock-leaf-edges-v1", h);
    }
    h = hash_text(std::format("pcrs-clock-tree-v13:{}:{}:{}:{}:{}", o.clock_leaf_drive_steps, o.clock_skew_rounds, o.clock_skew_period_fraction,
                              o.clock_skew_hold_margin_percent.value_or(-1.), o.clock_hold_area_um2),
                  h);
    h = hash_text(std::format("clock-domains:{}:{}:{}:{}:{}:{}:{}", o.clock_source_fork, o.clock_balance, o.clock_gate_merge_trials, o.clock_gate_leaf_trials,
                              o.clock_gate_clone_trials, o.clock_leaf_fanout, o.clock_leaf_radius_um),
                  h);
    if (o.clock_gated_leaves) {
      h = hash_text(std::format("clock-gated-leaves-v2:{}:{}", o.clock_gated_leaves, o.clock_gate_copies), h);
    }
    if (o.clock_hold_batch) {  // absent at the default, so existing identities stay valid
      h = hash_text(std::format("clock-hold-batch:{}", o.clock_hold_target_percent), h);
    }
    if (o.clock_hold_area_frac > 0 || o.clock_hold_max_cells > 0) {  // absent at the default
      h = hash_text(std::format("clock-hold-cap:{}:{}", o.clock_hold_area_frac, o.clock_hold_max_cells), h);
    }
    if (o.clock_reset_follow_sinks) {  // absent at the default
      h = hash_text("clock-reset-follow-sinks-v1", h);
    }
    if (o.clock_max_slew_percent > 0) {  // absent at the default, so existing identities stay valid
      h = hash_text(std::format("clock-max-slew:{}", o.clock_max_slew_percent), h);
    }
    if (o.clock_rcx) {
      h = hash_text("clock-placement-rcx-v1", h);
    }
    if (o.uses_clock_coupling() || (o.clock_rcx && o.clock_coupling)) {
      for (const auto& [name, cap] : o.clock_coupling->coupling_ff_um) {
        h = hash_text(std::format("clock-coupling:{}:{}:{}", name, cap.first, cap.second), h);
      }
    }
    h = hash_text("clock-layer-cap-v2:" + o.clock_layers + ":trunk:" + std::to_string(o.clock_trunk_drive_steps), h);
    if (o.clock_balance) {
      h = hash_text(o.clock_balance_unverified ? "clock-balance-unverified" : "clock-balance-verified", h);
      if (o.clock_balance_bounds) {  // absent at the default, so existing identities stay valid
        h = hash_text(std::format("clock-balance-bounds:{}", o.clock_balance_bounds), h);
      }
    } else if (o.clock_balance_unverified) {
      h = hash_text("clock-balance-unscored", h);
    }
    if (o.clock_schedule) {
      h = hash_text("clock-signed-arrivals-v2", h);
      for (const auto& [pin, ps] : o.clock_credits) {
        h = hash_text(std::format("{}:{}", pin, ps), h);
      }
    }
    if (o.clock_windows) {
      h = hash_text("clock-leaf-slacks-v1", h);
      if (o.clock_window_split) {  // absent when off
        h = hash_text("clock-window-split-v1", h);
      }
      if (o.clock_window_hold_loss > 0) {  // absent when off
        h = hash_text(std::format("clock-window-hold-loss:{}{}", o.clock_window_hold_loss, o.clock_window_hold_auto ? "+" : ""), h);
      }
    }
    if (o.clock_bypass_buffers) {  // absent when off
      h = hash_text("clock-bypass-buffers-v1", h);
    }
    if (o.clock_source_fork) {
      h = hash_text("sized-clock-source-root-v1", h);
    }
    for (const auto& [pin, target] : o.clock_arrival_targets) {
      const auto insertion = target.first ? std::format("{}", *target.first) : "liberty";
      h = hash_text(std::format("clock-target:{}:{}:{}:{}", pin.size(), pin, insertion, target.second), h);
    }
    for (const auto& [net, activity] : o.clock_activity) {
      h = hash_text(std::format("clock-activity:{}:{}:{}", net.size(), net, activity), h);
    }
    h = hash_text(std::format("clock-rc:{}:{}:{}:{}", o.clock_leaf_rc_scale[0], o.clock_leaf_rc_scale[1], o.clock_trunk_rc_scale[0], o.clock_trunk_rc_scale[1]),
                  h);
    if (o.clock_gate_raise_trials) {
      h = hash_text(std::format("clock-gate-raise:{}", o.clock_gate_raise_trials), h);
    }
    if (!o.clock_incremental_trials) {
      h = hash_text("full-clock-trials", h);
    }
    for (const auto& [pin, delay] : o.clock_leaf_delays_ps) {
      h = hash_text(std::format("clock-delay:{}:{}:{}", pin.size(), pin, delay), h);
    }
    if (o.clock_leaf_pull > 0) {
      h = hash_text(std::format("clock-leaf-centroids-v1:{}", o.clock_leaf_pull), h);
    }
    if (o.clock_leaf_pull > 0 && (o.clock_leaf_pull_reach_um > 0 || o.clock_leaf_pull_min > 0 || o.clock_leaf_pull_max > 0)) {
      h = hash_text(std::format("clock-leaf-rules-v1:{}:{}:{}", o.clock_leaf_pull_reach_um, o.clock_leaf_pull_min, o.clock_leaf_pull_max), h);
    }
    if (o.clock_gate_pull > 0) {  // absent at the default
      h = hash_text(std::format("clock-gate-centroids-v1:{}:{}", o.clock_gate_pull, o.clock_gate_pull_max), h);
    }
    if (o.clock_trunk_replant) {  // absent at the default, so existing identities stay valid
      h = hash_text("clock-trunk-replant-v1", h);
    }
    h = hash_text(std::format("clock-source-fanout:{}", o.clock_source_fanout), h);
    if (o.clock_trunk_fanout > 0) {
      h = hash_text(std::format("clock-trunk-fanout:{}", o.clock_trunk_fanout), h);
    }
    if (o.clock_fast_trunk) {  // absent when off
      h = hash_text("clock-fast-trunk-v1", h);
    }
    if (o.clock_gate_sizes) {  // absent at the default
      h = hash_text("clock-gate-sizes-v1", h);
    }
    for (const auto& [pin, steps] : o.clock_leaf_schedule) {
      h = hash_text(std::format("{}:{}:{}", pin.size(), pin, steps), h);
    }
  }
  if (o.wl_resynth) {
    h = hash_text("wl-resynth-v1", h);
  }
  h = hash_text(std::format("timing-slack-weights:{}:{}:pull:{}", o.timing_margin, o.timing_exponent, o.timing_pull), h);
  if (!o.size_explicit_cells) {
    h = hash_text("preserve-explicit-masters", h);
  }
  if (o.shared_timing_targets) {  // absent when off, so existing identities stay valid
    h = hash_text(std::format("shared-timing-targets:{}:{}", o.timing_window_percent, o.timing_max_cell_percent), h);
  }
  if (o.resynth_mffc) {
    h = hash_text("resynth-mffc-v1", h);
  }
  if (o.satlegalize_options.route_grid) {
    h = hash_text(std::format("sat-route-grid-v1:{}", o.satlegalize_options.route_guidance), h);
  }
  if (o.satlegalize_route_vias) {
    h = hash_text("satlegalize-route-vias-v1", h);
  }
  if (o.satlegalize_pg_after) {
    h = hash_text("satlegalize-pg-after-v1", h);
  }
  if (o.satlegalize_route) {
    h = hash_text(std::format("satlegalize-route-v2:{}", o.satlegalize_route_critical_fraction), h);
  }
  if (o.satlegalize) {
    const auto& a = o.satlegalize_options;
    h = hash_text(std::format("satlegalize:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}", a.backend, a.encoding, a.max_cells, a.max_candidates, a.max_windows, a.max_pairs,
                              a.move_sites, a.move_rows, a.conflicts, a.skip_conflicts, a.boundary_growth),
                  h);
    if (a.max_pairs_per_window || a.check_packing) {
      h = hash_text(std::format("satlegalize-search-v1:{}:{}", a.max_pairs_per_window, a.check_packing), h);
    }
    if (a.route_peak_floor) {
      h = hash_text(std::format("satlegalize-route-peak-floor:{}", a.route_peak_floor), h);
    }
    if (a.max_moved_cells) {
      h = hash_text(std::format("satlegalize-moved-cells:{}", a.max_moved_cells), h);
    }
    if (a.region_width_um || a.region_height_um || a.spill_neighbors) {
      h = hash_text(std::format("satlegalize-region-v1:{}:{}:{}:{}", a.region_width_um, a.region_height_um, a.spill_neighbors, a.spill_slack_margin_ps), h);
    }
  }
  if (o.legalize_timing_corrections) {
    h = hash_text(std::format("timing-corrections:{}", o.legalize_timing_corrections), h);
  }
  if (o.legalize_timing_strength > 0) {
    h = hash_text(std::format("timing-legalize:{}:{}", o.legalize_timing_strength, o.legalize_timing_threshold), h);
  }
  if (!o.optimization_pending) {
    const auto& t = o.terminal_legalize_options;
    if (t.pin_density > 0 || t.pin_footprint > 0) {
      h = hash_text(
          std::format("terminal-pin-density:{}:{}:{}:{}:{}", t.pin_density, t.pin_padding_max, t.pin_padding_rows, t.pin_footprint, t.pin_padding_critical), h);
    }
    h = hash_text(std::format("terminal-legalize:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}", t.max_density, t.critical_fraction, t.local_pair_fraction,
                              t.padding_sites, t.candidates, t.pair_move_sites, t.pair_move_rows, t.sat_conflicts, t.sat_rounds, t.critical_pair_limit,
                              t.local_pair_limit, t.backend, t.critical_padding_sites, t.critical_fanin_depth, t.joint_minimize_total, t.padding_max_extra_rows,
                              t.remainder_wire_weight),
                  h);
  }
  if (o.timing_spread_weight != 0) {
    h = hash_text(std::format("timing-spread:{}", o.timing_spread_weight), h);
  }
  if (o.fp_evaluate && o.macro_timing_interval > 0) {
    h = hash_text(std::format("macro-timing:{}:{}:{}:{}", o.macro_timing_interval, o.fp_timing_movement, o.fp_timing_after_density, o.fp_timing_max_updates),
                  h);
  }
  if (o.stop_overflow != .1 || o.initial_density_weight != .01) {
    h = hash_text(std::format("density-controls:{}:{}", o.stop_overflow, o.initial_density_weight), h);
  }
  h = hash_text(std::format("quadratic:{}:{}:{}", o.quadratic_seed_rounds, o.quadratic_seed_macro, o.quadratic_seed_handoff), h);
  if (o.seed != 1000) {
    h = hash_text(std::format("gp-seed:{}", o.seed), h);
  }
  if (o.fp_timing_max_updates != 10) {
    h = hash_text(std::format("fp-timing-budget:{}", o.fp_timing_max_updates), h);
  }
  if (o.fixed_macro_overlap_weight > 0) {
    h = hash_text(std::format("fixed-macro-overlap:{}", o.fixed_macro_overlap_weight), h);
  }
  if (o.cell_jump.depth > 1) {
    const auto& jump = o.cell_jump;
    h = hash_text(std::format("cell-jump:{}:{}:{}:{}", jump.depth, jump.settle, jump.interval, jump.fix_period), h);
  }
  if (o.gp_search.enabled) {
    const auto& a = o.gp_search;
    h = hash_text(std::format("gp_ab_v1:{}:{}:{}:{}:{}:{}:{}:{}:{}", a.start, a.interval, a.steps, a.rounds, a.filler_step, a.local_step, a.route_tolerance,
                              a.timing_tolerance, a.hpwl_tolerance),
                  h);
  }
  if (o.vanished_memory) {
    h = hash_text(std::format("vanished_memory_v5:{}:{}:{}:{}", o.vanished_memory_local_floor, o.vanished_memory_initial_scale,
                              o.vanished_memory_growth_iterations, o.vanished_memory_start),
                  h);
  }
  if (o.macro_transparency.enabled()) {
    h = hash_text(std::format("macro-transparency:{}:{}:{}:{}", o.macro_transparency.cycles, o.macro_transparency.warmup, o.macro_transparency.period,
                              o.macro_transparency.always),
                  h);
  }
  if (o.eco_connectivity_weight > 0) {
    h = hash_text(std::format("eco-connectivity:{}", o.eco_connectivity_weight), h);
  }
  if (o.detailed_iterations != 2) {
    h = hash_text(std::format("detail-iterations:{}", o.detailed_iterations), h);
  }
  if (!o.macro_detailed_place) {
    h = hash_text("macro-detail:false", h);
  }
  if (o.handoff_taps) {
    h = hash_text("handoff-taps-v1:" + placement_tech_profile(tech, o).name, h);
  }
  if (o.row_access) {
    h = hash_text("row-access:" + o.row_access->identity(), h);
  }
  for (const auto& [master, t] : o.multirow_templates) {
    h = hash_text("multirow-template:" + master, h);
    for (const auto access : t.half) {
      h = hash_text(ph::row_access_name(access), h);
    }
    if (!t.rail_twin.empty()) {
      h = hash_text("multirow-rail-twin-v1:" + t.rail_twin, h);
    }
  }
  if (o.pg != "none") {
    h = hash_text("native-pg-v1:" + o.pg, h);
  }
  if (o.tuned_pg) {
    for (const auto& stripe : o.tuned_pg->stripes) {
      h = hash_text(std::format("strap:{}:{}:{}:{}:{}", stripe.layer, stripe.width, stripe.spacing, stripe.pitch, stripe.offset), h);
    }
  }
  for (const auto& channel : o.pg_channels) {
    h = hash_text(
        std::format("pg-channel:{}:{}:{},{},{},{}", channel.style, channel.layer, channel.region.xl, channel.region.yl, channel.region.xh, channel.region.yh),
        h);
  }
  if (o.pg_channel_max_ir_drop_v) {
    h = hash_text(std::format("pg-channel-max-ir-drop-v:{}", *o.pg_channel_max_ir_drop_v), h);
  }
  for (const auto& kind : o.ware_as_macro) {
    h = hash_text("macro-ware-v5:" + kind, h);
  }
  if (!o.macro_legalize_cells) {
    h = hash_text("macro-legalize-cells:false", h);
  }
  if (o.route_handoff || o.wished) {
    h = hash_text(std::format("placement-cell-policy:{}:{}", o.route_handoff, o.wished), h);
  }
  h = hash_text(std::format("final-timing-start:{}", o.final_timing_start), h);
  h = hash_text("final-timing-schedule:" + o.final_timing_schedule, h);
  {
    std::string milestones;
    for (double m : o.timing_milestones) {
      milestones += std::format("{},", m);
    }
    h = hash_text("timing-milestones:" + milestones, h);
  }
  if (o.final_independent_timing) {
    h = hash_text("final-independent-timing:true", h);
  }
  if (o.wirelength_gamma_end != .05) {
    h = hash_text(std::format("wirelength-gamma-end:{}", o.wirelength_gamma_end), h);
  }
  if (o.warm_refinement) {
    h = hash_text("warm-refinement-smoothing", h);
  }
  if (o.min_iterations != 40) {
    h = hash_text(std::format("gp-min:{}", o.min_iterations), h);
  }
  if (o.post_density_factor) {
    // The native default patience selects which post-density iterate survives.
    h = hash_text(std::format("gp-post-density:{}:{}:{}", o.post_density_factor, o.convergence_tolerance, dp::Options{}.post_density_patience), h);
  }
  if (!o.keep_timed_buffers) {
    h = hash_text("drop-timed-buffers", h);
  }
  if (!o.flatten_clock_gates) {
    h = hash_text("no-clock-gate-flatten", h);
  }
  if (o.boundarypins.enabled) {
    h = hash_text(std::format("boundarypins:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}", o.boundarypins.split, o.boundarypins.order, o.boundarypins.align,
                              o.boundarypins.iterations, o.boundarypins.max_displacement_um, o.boundarypins.settle_iterations, o.boundarypins.pitch_um,
                              o.region.merge_um, o.region.max_cells, o.region.cut),
                  h);
  }
  if (o.boundarypins.enabled && (o.boundarypins.clean_cuts || o.boundarypins.align_near > 0)) {
    h = hash_text(std::format("boundarypins-cuts:{}:{}:{}", o.boundarypins.clean_cuts, o.boundarypins.align_near, o.boundarypins.clean_cuts_auto), h);
  }
  if (o.legroute) {
    const auto& l = o.legroute_options;
    if (l.exclusions_block_routing) {
      h = hash_text("legroute:hard-routing-exclusions", h);
    }
    h = hash_text(std::format("legroute-v23:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}", l.cell_density_limit, l.internal_pin_limit,
                              l.external_pin_limit, l.hard_pin_limit, l.maze_gate_share, l.pin_charge, l.pin_stub, l.tile_rows, l.tile_flops,
                              legroute_capacity_share(o), l.route_escape, l.reserved_tracks, l.clock_charge, l.rib_tiles, l.crit_window, l.global_pattern,
                              l.global_margin, l.global_rounds, l.global_astar_weight, o.allow_increase_area),
                  h);
    if (l.crit_max_percent < 100) {
      h = hash_text(std::format("legroute-crit-max:{}", l.crit_max_percent), h);
    }
    h = hash_text(l.route_layers, h);
    if (!o.legroute_verdict_real) {  // the stop judges the comfort plan (synth.place.legroute.verdict=comfort)
      h = hash_text("legroute-verdict:comfort", h);
    }
    if (l.pg_partial_tracks || l.share_from_profile || l.global_rip_window || l.real_share > 0) {  // p5g capacity model
      h = hash_text(std::format("legroute-p5g:{}:{}:{}:{}", l.pg_partial_tracks, l.share_from_profile, l.global_rip_window, l.real_share), h);
    }
    if (l.pg_partial_from_profile) {  // place.legroute.pg_partial_tracks=auto: the profile decides
      h = hash_text("legroute-pg-partial:profile", h);
    }
    const auto& p = o.legroute_plan;
    h = hash_text(std::format("legroute-plan:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}", p.rounds, p.iterations, p.net_pops, p.max_inflate, p.local_tiles,
                              p.min_iterations, p.timing_interval, p.max_degradation.str(), p.route_model, p.route_interval, p.route_net_pops),
                  h);
    if (p.dense) {
      h = hash_text("legroute-dense-v1", h);
    }
    if (p.inflate == "tile") {
      h = hash_text(std::format("legroute-plan-tile:{}:{}:{}:{}:{}:{}:{}", p.tile_min_congestion, p.tile_exponent, p.tile_max_ratio, p.tile_budget,
                                p.tile_budget_parts, p.tile_patience, p.tile_rounds),
                    h);
    }
  }
  if (!o.legroute && !o.legroute_options.route_layers.empty()) {
    h = hash_text("signal-layers:" + o.legroute_options.route_layers, h);  // memory-proxy, IO and region track layers
  }
  if (o.virtual_fillers && o.macro_fill_cell_space) {
    h = hash_text("macro-cell-space-fillers-v1", h);
  }
  if (o.virtual_fillers && o.macro_filler_fraction > 0) {
    h = hash_text(std::format("macro-sized-fillers-v1:{}", o.macro_filler_fraction), h);
  }
  if (o.virtual_fillers) {
    h = hash_text(std::format("virtual-fillers:{}:{}:{}:{}", o.virtual_filler_max_count, o.virtual_filler_fraction, o.virtual_filler_cell_scale,
                              o.virtual_filler_bin_fraction),
                  h);
    if (o.virtual_filler_max_count == 0) {
      h = hash_text("derived-filler-limit-v1", h);
    }
  }
  if (o.route_bins) {
    h = hash_text(std::format("route-grid:{}", o.route_bins), h);
  }
  if (o.legalize_bins) {
    h = hash_text(std::format("legalize-bin-grid:{}", o.legalize_bins), h);
  }
  if (o.dynamic_bins || o.local_density_weight > 0 || o.macro_cell_density_weight > 0 || o.macro_density_pull_weight > 0) {
    h = hash_text(std::format("local-spread:{}:{}:{}:{}:{}:{}:{}", o.dynamic_bins, o.bin_max, o.local_density_weight, o.local_density_bins,
                              o.local_density_range, o.local_density_jitter, o.local_density_target),
                  h);
    h = hash_text(std::format("local-spread-reach:{}", o.local_density_reach), h);
  }
  if (o.cell_repulsion_weight > 0) {
    h = hash_text(std::format("cell-repulsion:{}:{}:{}", o.cell_repulsion_weight, o.cell_repulsion_reach, o.cell_repulsion_start), h);
  }
  if (o.macro_cell_density_weight > 0) {
    h = hash_text(std::format("macro-cell-density-long-range:{}:{}", o.macro_cell_density_weight, o.macro_cell_density_reach), h);
  }
  if (o.local_density_weight > 0 && o.local_density_target >= 0) {
    h = hash_text(std::format("local-density-target:{}", o.local_density_target), h);
  }
  if (o.macro_density_pull_weight > 0) {
    h = hash_text(std::format("macro-density-pull:{}:{}", o.macro_density_pull_weight, o.macro_density_pull_range), h);
  }
  if (o.exact_cell_density) {
    h = hash_text("exact-cell-density", h);
  }
  if (o.density_upper_bound) {
    h = hash_text("density-upper-bound", h);
  }
  if (o.fp_place) {
    h = hash_text(std::format("centroid-copies:per-parent:{}", o.fp_min_copies), h);
    if (o.fp_min_macros != 2) {
      h = hash_text(std::format("centroid-min-macros:{}", o.fp_min_macros), h);
    }
  }
  if (o.fp_place) {
    h = hash_text(std::format("fp-timing:{}:{}:{}:{}", o.fp_timing_interval, bool(o.fp_evaluate), o.fp_resize, bool(o.gp_rank)), h);
    if (o.fp_resize && o.resize_engine != "legacy") {
      h = hash_text(std::format("resize-engine:{}:{}", o.resize_engine, o.resize_vt_swap), h);
    }
    if (o.fp_resize) {
      for (const auto& pattern : o.resize_dont_use) {
        h = hash_text("dont-use:" + pattern, h);
      }
    }
    h = hash_text(std::format("fp-movement:{}", o.fp_timing_movement), h);
    if (o.fp_timing_after_density) {
      h = hash_text("fp-timing-after-density", h);
    }
    h = hash_text(std::format("floorplan:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}", o.fp_iterations, o.fp_minimum, o.fp_attraction, o.fp_repulsion, o.fp_anchor,
                              o.fp_snap.alignment_tolerance, o.fp_snap.spacing_tolerance, o.fp_snap.spacing_penalty, o.fp_snap.symmetry_tolerance,
                              o.fp_snap.max_displacement),
                  h);
  }
  if (o.fp_place && o.fp_anchor_macros_only) {
    h = hash_text("fp:macro-only-frozen-anchors", h);
  }
  if (o.fp_place && o.fp_distance_attraction) {
    h = hash_text(std::format("fp:distance-attraction:{}", o.fp_attraction_outside), h);
  }
  if (o.fp_place && o.fp_snap_enabled) {
    h = hash_text("fp:circle-core-bounds", h);
  }
  if (o.fp_place && o.fp_parent_weight > 0) {
    h = hash_text(std::format("fp:parent-spring:{}:{}", o.fp_parent_weight, o.fp_parent_outside), h);
  }
  if (o.fp_place && !o.fp_snap_enabled) {
    h = hash_text("fp:no_snap", h);
  }
  if (o.fp_place && o.fp_colors) {
    h = hash_text("fp:uncovered-colors", h);
    if (o.fp_color_source != "synthesis" || o.fp_color_minimum != -1) {
      h = hash_text(std::format("fp-colors:{}:{}", o.fp_color_source, o.fp_color_minimum), h);
      if (o.fp_color_source == "memory_first") {
        h = hash_text(std::format("memory-first:{}", o.fp_color_maximum), h);
      }
    }
  }
  if (!o.io_layers.empty()) {
    h = hash_text("io-layers:" + o.io_layers, h);
  }
  if (o.io_spread) {
    h = hash_text("io:spread-on-routing-tracks", h);
  }
  if (o.io_macro_detour) {
    h = hash_text("io:macro-detour", h);
  }
  if (o.fp_place && o.fp_pin_adjust) {
    h = hash_text(std::format("fp-pins:{}:{}:{}", o.fp_pin_interval, o.fp_pin_step, o.fp_pin_improvement), h);
  }
  if (o.macro_pin_adjust) {
    h = hash_text(std::format("macro-pins:{}:{}:{}", o.macro_pin_interval, o.macro_pin_step, o.macro_pin_improvement), h);
  }
  if (o.scale_macro_density || o.automatic_bins || o.exact_macro_density || o.adaptive_density || o.routability || o.macro_overlap_weight || o.macro_jitter
      || o.schedule_iterations || o.io_iterations) {
    h = hash_text(std::format("repulsion:{}:{}:{}:{}:{}:{}:{}:{}:{}", o.automatic_bins, o.exact_macro_density, o.adaptive_density, o.routability,
                              o.macro_overlap_weight, o.macro_jitter, o.schedule_iterations, o.io_iterations, o.scale_macro_density),
                  h);
  }
  if (o.macro_snap) {
    h = hash_text(o.macro_snap_mode, h);
    const auto& p = o.macro_snap_options;
    h = hash_text(
        std::format("scope-size-snap:{}:{}:{}:{}:{}", p.alignment_tolerance, p.spacing_tolerance, p.spacing_penalty, p.symmetry_tolerance, p.max_displacement),
        h);
  }
  if (o.fp_align_weight > 0) {
    h = hash_text(std::format("centroid-alignment:{}:{}:{}:{}", o.fp_align_weight, o.fp_align_sigma, o.fp_align_start, o.fp_align_full), h);
  }
  if (o.macro_align_weight > 0 && o.macro_align_global) {
    h = hash_text("global-master-strip-alignment-v1", h);
  }
  if (o.macro_align_weight > 0 || o.macro_snap) {
    h = hash_text(std::format("alignment:{}:{}:{}:{}:{}:{}:{}:{}:{}", o.macro_align_weight, o.macro_align_sigma, o.macro_align_start, o.macro_align_full,
                              o.macro_align_overlap_boost, o.macro_align_nearest, o.macro_snap, o.macro_snap_tolerance, o.macro_snap_weight),
                  h);
  }
  h = hash_text(std::format("route-model:{}:{}:{}", o.route_model, o.route_degree, o.route_accuracy), h);
  h = hash_text(std::format("route-pin-share:{}:{}", o.route_pin_capacity, o.route_layer_adjustment), h);
  if (o.tile_spread) {
    h = hash_text("tile-spread:v1", h);
  }
  for (const auto* stage : {&o.fp_route, &o.macro_route, &o.final_route}) {
    h = hash_text(std::format("route-stage:{}:{}:{}:{}:{}:{}", stage->model, stage->policy.switch_overflow, stage->policy.target_overflow, stage->policy.hold,
                              stage->policy.probe, stage->policy.probe_iterations),
                  h);
  }
  if (o.routability && !o.routability_charge_compensation) {
    h = hash_text("inflation-only-charge", h);
  }
  if (o.routability && o.routability_charge_compensation && o.routability_fixed_charge_level) {
    h = hash_text("fixed-charge-level", h);
  }
  if (o.runaway_plateau_samples > 0) {
    h = hash_text(std::format("runaway-plateau:{}", o.runaway_plateau_samples), h);
  }
  if (o.routability) {
    h = hash_text("opaque-macro-routing-v1", h);
    if (o.routability_macro_weight > 0) {
      h = hash_text(std::format("macro-route-pressure:{}:{}", o.routability_macro_weight, o.routability_macro_range), h);
    }
  }
  if (o.cohesion > 0) {
    h = hash_text(std::format("cohesion:{}", o.cohesion), h);
  }
  if (o.centroid_strength != 0.1) {
    h = hash_text(std::format("centroid-strength:{}", o.centroid_strength), h);
  }
  if (o.preserve_imported_ties) {
    h = hash_text("preserve-imported-ties", h);
  }
  if (o.cell_constants != Cell_constants::own) {
    h = hash_text(std::format("cell-constants:{}", int(o.cell_constants)), h);
  }
  if (o.unknown_const_zero) {
    h = hash_text("unknown-const-zero", h);
  }
  if (o.ignore_tie) {
    h = hash_text("ignore-tie", h);
  }
  if (o.macro_mode == "h2d") {
    h = hash_text(mp::parameter_key(o.macro_parameters), h);
  }
  for (const auto& [name, weight] : o.net_weights) {
    h = hash_text(std::format("{}:{}", name, weight), h);
  }
  for (const auto& [name, share] : o.reader_pulls) {
    h = hash_text(std::format("reader:{}:{}", name, share), h);
  }
  return std::format("{:016x}", h);
}
}  // namespace
namespace place_impl {
// Match characterized constant functions to physically usable cells. Neither
// technology names nor conventional tie/pin spellings identify their polarity.
// X-symmetric masters rank first so alternating N/FS rows stay usable.
std::array<std::optional<Tie_cell>, 2> find_tie_cells(const Options& options, const ph::Technology& tech, const std::string& site_name) {
  std::array<std::optional<Tie_cell>, 2> selected;
  const auto& site = tech.sites.at(site_name);
  for (const auto& cell : options.technology().cells.constants) {
    const auto it = tech.macros.find(cell.name);
    if (it == tech.macros.end()) {
      continue;
    }
    const auto& macro = it->second;
    const auto aligned = [](double value) { return std::abs(value - std::round(value)) < 1e-6; };
    if (!macro.klass.starts_with("CORE") || (!macro.site.empty() && macro.site != site_name) || !std::isfinite(macro.width * macro.height) || macro.width <= 0
        || macro.height <= 0 || !aligned(macro.width / site.width) || !aligned(macro.height / site.height)) {
      continue;
    }
    bool usable = true;
    for (const auto& [name, value] : cell.outputs) {
      (void)value;
      const auto pin = macro.pins.find(name);
      usable &= pin != macro.pins.end() && pin->second.direction == "OUTPUT" && !pin->second.shapes.empty();
    }
    for (const auto& [name, pin] : macro.pins) {
      if (pin.use != "POWER" && pin.use != "GROUND") {
        usable &= pin.direction == "OUTPUT" && std::any_of(cell.outputs.begin(), cell.outputs.end(), [&](const auto& output) { return output.first == name; });
      }
    }
    if (!usable) {
      continue;
    }
    for (const auto& [name, value] : cell.outputs) {
      if (!options.tie_masters[value].empty() && options.tie_masters[value] != cell.name) {
        continue;
      }
      Tie_cell candidate{cell, name, macro.width * macro.height, !macro.symmetry_x};
      auto& best = selected[value];
      if (!best
          || std::tie(candidate.flipless, candidate.area, candidate.cell.name, candidate.output)
                 < std::tie(best->flipless, best->area, best->cell.name, best->output)) {
        best = std::move(candidate);
      }
    }
  }
  for (int value = 0; value < 2; ++value) {
    if (!options.ignore_tie && !options.tie_masters[value].empty() && !selected[value]) {
      throw std::runtime_error(std::format("requested tie-{} master {} has no usable constant output for this site", value, options.tie_masters[value]));
    }
  }
  return selected;
}
std::shared_ptr<hhds::GraphIO> constant_cell_io(hhds::GraphLibrary& library, const std::string& master_name, const liberty::Constant_cell* model) {
  auto tie_io = library.find_io(master_name);
  if (!tie_io) {
    tie_io = library.create_io(master_name);
  }
  if (!tie_io->get_input_pin_decls().empty()) {
    throw std::runtime_error("constant cell declaration has inputs: " + master_name);
  }
  if (model) {
    hhds::Port_id next = 0;
    for (const auto& decl : tie_io->get_output_pin_decls()) {
      next = std::max(next, static_cast<hhds::Port_id>(decl.port_id + 1));
      if (decl.bits != 1 || std::none_of(model->outputs.begin(), model->outputs.end(), [&](const auto& pin) { return pin.first == decl.name; })) {
        throw std::runtime_error("incompatible constant cell declaration: " + master_name);
      }
    }
    for (const auto& [name, polarity] : model->outputs) {
      (void)polarity;
      const auto& decls = tie_io->get_output_pin_decls();
      if (std::none_of(decls.begin(), decls.end(), [&](const auto& decl) { return decl.name == name; })) {
        tie_io->add_output(name, next++);
        tie_io->set_bits(name, 1);
        tie_io->set_unsign(name, true);
      }
    }
  }
  return tie_io;
}
std::string pin_name(Pin pin) {
  auto n = pin.get_master_node();
  if (auto io = n.get_subnode_io()) {
    const auto& decls = pin.is_driver() ? io->get_output_pin_decls() : io->get_input_pin_decls();
    for (const auto& d : decls) {
      if (d.port_id == pin.get_port_id()) {
        return d.name;
      }
    }
  }
  return std::string(pin.get_pin_name());
}
std::string bit_name(const std::string& name, int bits, int bit) { return bits > 1 ? std::format("{}[{}]", name, bit) : name; }
}  // namespace place_impl
namespace {
#ifdef DREAMPLACE_NATIVE_PIN_TIMING_API
dp::PinTiming shared_pin_timing(const std::vector<Endpoint>& pins, const dp::Design& design, const timing::Feedback& feedback, const Options& options,
                                const Prects_networks& controls) {
  dp::PinTiming result;
  result.coefficient = options.timing_max_weight - 1;
  result.driver.assign(design.pin2node.size(), -1);
  result.weight.assign(design.pin2node.size(), 0);
  for (size_t net = 0; net + 1 < design.flat_net2pin_start.size(); ++net) {
    const int begin = design.flat_net2pin_start[net], end = design.flat_net2pin_start[net + 1];
    if (end - begin < 2 || (!design.net_mask.empty() && !design.net_mask[net])) {
      continue;
    }
    const auto driver = design.flat_net2pin[begin];
    const auto& from = pins[driver];
    if (controls.pins.contains(from.label()) || feedback.pin_rank(from.instance.str(), from.pin.str()).clock) {
      continue;
    }
    for (int i = begin + 1; i < end; ++i) {
      const auto sink = design.flat_net2pin[i];
      const auto& to = pins[sink];
      const auto pin = feedback.pin_rank(to.instance.str(), to.pin.str());
      if (pin.criticality <= 0 || pin.clock || controls.pins.contains(to.label())) {
        continue;
      }
      result.driver[sink] = driver;
      result.weight[sink] = std::pow(pin.criticality, options.timing_exponent);
    }
  }
  return result;
}
// The pull between the pins of slow paths (Options::timing_pull), from the share of it that each reader gets, by pin. It grows with the
// distance as the delay of the wire does.
dp::PinTiming pull_readers(const dp::Design& design, const std::vector<double>& share, const Options& options) {
  dp::PinTiming result;
  result.coefficient = options.timing_pull;
  const double dbu = options.technology().lef.dbu;
  const auto growth = wire_delay_growth(options);
  result.growth_distance = growth.reach * dbu;
  result.growth_limit = growth.limit * dbu;
  result.driver.assign(design.pin2node.size(), -1);
  result.weight.assign(design.pin2node.size(), 0);
  for (size_t pin = 0; pin < share.size(); ++pin) {
    const int net = design.pin2net[pin], driver = design.flat_net2pin[design.flat_net2pin_start[net]];
    if (share[pin] > 0 && driver != static_cast<int>(pin) && (design.net_mask.empty() || design.net_mask[net])) {
      result.driver[pin] = driver;
      result.weight[pin] = share[pin];
    }
  }
  return result;
}
// The row of each pin of the design in a ranking. The labels are looked up once per layout: global placement refreshes its pulls often.
struct Ranked_pins {
  std::shared_ptr<const timing::Feedback::Ranking::Layout> layout;
  std::vector<size_t> rows;
};
// The pulls that follow from the timing of a placement; none without a clock period to compare the slack with.
std::optional<dp::PinTiming> pull_slow_paths(const std::vector<Endpoint>& pins, const dp::Design& design, const timing::Feedback& feedback,
                                             const Options& options, const Prects_networks& controls, Ranked_pins& ranked) {
  const auto* ranking = feedback.ranking();
  if (ranking && !ranking->layout) {
    return std::nullopt;
  }
  if (ranking && (ranked.layout != ranking->layout || ranked.rows.size() != pins.size())) {
    ranked.layout = ranking->layout;
    ranked.rows.clear();
    for (const auto& pin : pins) {
      ranked.rows.push_back(ranked.layout->find(Pin_label(pin.instance, pin.pin)));
    }
  }
  const auto rank = [&](int pin) {
    if (!ranking) {
      return feedback.pin_rank(pins[pin].instance.str(), pins[pin].pin.str());
    }
    const auto row = ranked.rows[pin];
    return row < ranking->values.size() ? ranking->values[row] : timing::Feedback::Ranking::Pin{};
  };
  const std::unordered_set<Pin_label> excluded(controls.pins.begin(), controls.pins.end());
  const auto control = [&](int pin) { return !excluded.empty() && excluded.contains(Pin_label(pins[pin].instance, pins[pin].pin)); };
  std::vector<Timed_reader> readers;
  std::vector<int> reader_pins;
  for (size_t net = 0; net + 1 < design.flat_net2pin_start.size(); ++net) {
    const int begin = design.flat_net2pin_start[net], end = design.flat_net2pin_start[net + 1];
    if (end - begin < 2 || (!design.net_mask.empty() && !design.net_mask[net]) || rank(design.flat_net2pin[begin]).clock
        || control(design.flat_net2pin[begin])) {
      continue;
    }
    for (int i = begin + 1; i < end; ++i) {
      const int pin = design.flat_net2pin[i];
      const auto timed = rank(pin);
      const double period = timed.period > 0 ? timed.period : feedback.clock_period;
      if (!timed.clock && std::isfinite(timed.slack) && period > 0 && !control(pin)) {
        readers.push_back({timed.slack, period});
        reader_pins.push_back(pin);
      }
    }
  }
  if (readers.empty()) {
    return {};
  }
  const auto pulls = critical_pulls(readers, options.timing_exponent);
  std::vector<double> share(design.pin2node.size(), 0);
  for (size_t i = 0; i < pulls.size(); ++i) {
    share[reader_pins[i]] = pulls[i];
  }
  return pull_readers(design, share, options);
}
#endif
std::map<std::string, FloorplanPorts> floorplan_ports(const liberty::Cell_library& library) {
  std::map<std::string, FloorplanPorts> ports;
  for (const auto& c : library.drives) {
    if (c.sequential) {
      ports[c.name].kind = color::Floorplan_kind::barrier;
    }
  }
  auto flops = library.dffs;
  for (const auto& c : library.async_dffs) {
    flops.push_back(c);
  }
  for (const auto& c : library.latches) {
    flops.push_back(c);
  }
  for (const auto& c : flops) {
    auto& p = ports[c.name];
    p.kind = color::Floorplan_kind::state;
    p.input_allowlist = true;
    p.data.insert(c.d_pin);
    p.controls.insert(c.clk_pin);
    if (!c.reset0_pin.empty()) {
      p.controls.insert(c.reset0_pin);
    }
    if (!c.reset1_pin.empty()) {
      p.controls.insert(c.reset1_pin);
    }
  }
  for (const auto& c : library.memories) {
    auto& p = ports[c.name];
    p.kind = color::Floorplan_kind::macro;
    p.input_allowlist = true;
    for (const auto& pin : c.pins) {
      if (pin.address_data_input) {
        p.data.insert(pin.name);
      }
      if (pin.clock_input) {
        p.controls.insert(pin.name);
      }
    }
  }
  for (const auto& c : library.icgs) {
    ports[c.name].kind = color::Floorplan_kind::barrier;
  }
  for (const auto& c : library.constants) {
    ports[c.name].kind = color::Floorplan_kind::barrier;
    ports[c.name].constant = true;
  }
  return ports;
}
void collect_control_roles(hhds::Graph& graph, Resolver& resolve, Prects_library& roles) {
  if (!roles.override_controls) {
    roles.ports.clear();
    roles.pins.clear();
  }
  roles.clock_ports.clear();
  roles.clock_pins.clear();
  roles.published_clock_drivers.clear();
  roles.reset_ports.clear();
  roles.reset_pins.clear();
  const auto collect = [&](const hhds::Node_class& node) {
    for (auto pin : node.out_sorted_pins()) {
      if (!gu::signal_roles_of(pin)) {
        continue;
      }
      // With pass.pcrs a reset is ordinary data behind its own pipelined tree: only clock roles stay controls.
      if (roles.reset_is_data && (gu::signal_roles_of(pin) & attrs::signal_reset) && !(gu::signal_roles_of(pin) & attrs::signal_clock)) {
        continue;
      }
      for (int bit = 0; bit < std::max(1, gu::bits_of(pin)); ++bit) {
        const auto endpoint = resolve.bit(pin, bit);
        if (endpoint.constant >= 0) {
          continue;
        }
        const bool port = endpoint.instance == "PIN";
        const auto label = endpoint.label();
        if (gu::is_published_clock_driver(pin)) {
          roles.published_clock_drivers.emplace(endpoint.instance, endpoint.pin);
        }
        if (!roles.override_controls) {
          (port ? roles.ports : roles.pins).insert(label);
        }
        if (gu::signal_roles_of(pin) & attrs::signal_clock) {
          (port ? roles.clock_ports : roles.clock_pins).insert(label);
        }
        if (gu::signal_roles_of(pin) & attrs::signal_reset) {
          (port ? roles.reset_ports : roles.reset_pins).insert(label);
        }
      }
    }
  };
  collect(graph.get_input_node());
  for (auto node : graph.body().nodes()) {
    collect(node);
  }
}
// DREAMPlace's macro legalizer reports "DREAMPlace macro legalization failed" when no legal macro pose was found.
bool macro_legalization_failure(const std::exception& error) {
  return std::string_view(error.what()).find("macro legalization failed") != std::string_view::npos;
}
// An explicit macro.pdn=gap|align is a hard requirement: say which channel could not be met and what degrades.
std::string pdn_legalization_error(const View& v, const ph::Technology& tech, const Options& options, const std::exception& error) {
  const auto& level = v.pdn_ladder.at(v.pdn_level);
  return std::format(
      "{}: the macros cannot be legalized with the macro.pdn={} channel {:.2f} x {:.2f} um (power-grid spacing). "
      "macro.pdn=auto degrades to the aligned and then the metal-spacing channel; macro.pdn=off drops the power-grid "
      "spacing; or enlarge the core / lower the macro count",
      error.what(), options.macro_pdn, double(level.channel_x) / tech.dbu, double(level.channel_y) / tech.dbu);
}
// Switch the placement to macro.pdn ladder entry `index`: the channel and the lattice snap follow it.
void set_pdn_level(View& v, size_t index) {
  const auto& level = v.pdn_ladder.at(index);
  v.pdn_level = index;
  v.channel_x = level.channel_x;
  v.channel_y = level.channel_y;
  v.pdn_align = v.pdn_rules && level.level == Pg_macro_level::align;
}
// The planning pad on the solver's own site/row lattice (the native solver rounds halos up to it), rounded down so
// the pad never exceeds the channel: a channel below one site/row per side adds no native padding, and the track
// alignment opens the remainder.
std::pair<int64_t, int64_t> plan_pad(const View& v, int64_t channel_x, int64_t channel_y) {
  const auto sx = std::max<int64_t>(1, std::llround(v.design.layout.site_width));
  const auto sy = std::max<int64_t>(1, std::llround(v.design.layout.row_height));
  return {std::max(v.halo_x, (channel_x + 1) / 2 / sx * sx), std::max(v.halo_y, (channel_y + 1) / 2 / sy * sy)};
}
bool planned_hard_macro(const Cell& c, const ph::Technology& tech) {
  return !c.locked && c.place.status != Status::FIXED && c.place.status != Status::LOCKED && ph::hard_macro(tech.macros.at(c.macro))
         && ph::placement_mask({c.name, c.macro, c.place}, tech) == ph::Placement_mask::none;
}
// macro.pdn=auto picks its starting level once the solver core is known (v.design.layout):
//  * with movable hard macros, the strongest level whose padded macros can fit the core at all
//    (pg_macro_boxes_fit on the native legalizer's footprints: the planning pad, rounded up to sites/rows); a level
//    that cannot fit is recorded as infeasible and never attempted. Macro legalization may still degrade further.
//  * with every hard macro fixed (a staged final pass, a later timing/repair pass on a planned frame), the strongest
//    level whose channel the frame keeps, so the stages after a degraded macro plan agree with it.
void select_pdn_level(View& v, const ph::Technology& tech) {
  if (v.pdn_selected) {
    return;
  }
  v.pdn_selected = true;
  if (v.pdn_ladder.size() < 2) {
    return;
  }
  const auto& l = v.design.layout;
  const auto core_w = std::llround(l.xh - l.xl), core_h = std::llround(l.yh - l.yl);
  const auto sx = std::max<int64_t>(1, std::llround(l.site_width)), sy = std::max<int64_t>(1, std::llround(l.row_height));
  std::vector<const Cell*> movable, fixed;
  for (const auto& c : v.cells) {
    if (!ph::hard_macro(tech.macros.at(c.macro)) || ph::placement_mask({c.name, c.macro, c.place}, tech) != ph::Placement_mask::none) {
      continue;
    }
    (planned_hard_macro(c, tech) ? movable : fixed).push_back(&c);
  }
  size_t chosen = v.pdn_ladder.size() - 1;
  if (!movable.empty()) {
    for (size_t i = 0; i < v.pdn_ladder.size(); ++i) {
      const auto [px, py] = plan_pad(v, v.pdn_ladder[i].channel_x, v.pdn_ladder[i].channel_y);
      std::vector<Pg_macro_box> boxes;
      for (const auto* c : movable) {
        boxes.push_back({(c->place.width + 2 * px + sx - 1) / sx * sx, (c->place.height + 2 * py + sy - 1) / sy * sy});
      }
      for (const auto* c : fixed) {  // fixed bodies (and their halo) clipped to the core
        const auto xl = std::max<int64_t>(c->place.x - v.halo_x, std::llround(l.xl));
        const auto yl = std::max<int64_t>(c->place.y - v.halo_y, std::llround(l.yl));
        const auto xh = std::min<int64_t>(c->place.x + c->place.width + v.halo_x, std::llround(l.xh));
        const auto yh = std::min<int64_t>(c->place.y + c->place.height + v.halo_y, std::llround(l.yh));
        if (xh > xl && yh > yl) {
          boxes.push_back({xh - xl, yh - yl});
        }
      }
      if (i + 1 == v.pdn_ladder.size() || pg_macro_boxes_fit(boxes, core_w, core_h)) {
        chosen = i;
        break;
      }
      v.pdn_attempts.push_back({v.pdn_ladder[i].level, v.pdn_ladder[i].channel_x, v.pdn_ladder[i].channel_y, "infeasible"});
    }
  } else {
    std::vector<const Cell*> sorted = fixed;
    std::sort(sorted.begin(), sorted.end(), [](auto a, auto b) { return std::pair{a->place.x, a->name} < std::pair{b->place.x, b->name}; });
    const auto keeps = [&](int64_t cx, int64_t cy) {
      for (size_t i = 0; i < sorted.size(); ++i) {
        const auto& a = sorted[i]->place;
        for (size_t j = i + 1; j < sorted.size() && sorted[j]->place.x < a.x + a.width + cx; ++j) {
          const auto& b = sorted[j]->place;
          if (b.y < a.y + a.height + cy && a.y < b.y + b.height + cy) {
            return false;
          }
        }
      }
      return true;
    };
    for (size_t i = 0; i < v.pdn_ladder.size(); ++i) {
      if (keeps(v.pdn_ladder[i].channel_x, v.pdn_ladder[i].channel_y)) {
        chosen = i;
        break;
      }
    }
    v.pdn_attempts.push_back({v.pdn_ladder[chosen].level, v.pdn_ladder[chosen].channel_x, v.pdn_ladder[chosen].channel_y, "frame"});
  }
  set_pdn_level(v, chosen);
}
// A timing checkpoint borrows connectivity and solver geometry. Ordinary GP
// retains fractional pin positions. Legal checkpoints round positions and apply
// row/macro orientations without copying topology or rebuilding native arrays.
// None of these references escape the synchronous checkpoint.
// macro.pdn alignment lattice for the current frame: strap origin at the row core's lower-left corner (or the
// macro.pdn_origin override), windows for the resolved macro channel.
std::optional<Pg_macro_alignment> macro_pdn_alignment(const View& v, const ph::Technology& tech) {
  if (!v.pdn_align || v.fp.rows.empty()) {
    return std::nullopt;
  }
  std::array<int64_t, 2> origin{std::numeric_limits<int64_t>::max(), std::numeric_limits<int64_t>::max()};
  for (const auto& row : v.fp.rows) {
    origin[0] = std::min(origin[0], row.x);
    origin[1] = std::min(origin[1], row.y);
  }
  if (v.pdn_origin) {
    origin = *v.pdn_origin;
  }
  // Two manufacturing grids of tolerance: a downstream flow re-snapping macro origins stays on the lattice.
  auto alignment = pg_macro_alignment(*v.pdn_rules, {v.channel_x, v.channel_y}, origin, tech.dbu, 2 * channel_grid(tech));
  if (!alignment.active()) {
    return std::nullopt;
  }
  return alignment;
}
using CentroidSample = dp::CentroidSample;
auto summarize_centroids(const dp::Design& d) { return dp::detail::centroid_summary(d); }
// Restore the complete imported connectivity (synth.place unresolved DEF nets), including
// intrinsic single-pin outputs absent from the placement graph's edge view.
void restore_imported_source_nets(ph::Floorplan& frame, const ph::Floorplan& source) {
  using Endpoints = std::vector<std::pair<std::string, std::string>>;
  const auto endpoints = [](const ph::Net& n) {
    Endpoints out;
    for (const auto& p : n.connections) {
      out.emplace_back(p.instance, p.pin);
    }
    std::ranges::sort(out);
    return out;
  };
  std::map<Endpoints, size_t> source_ids;
  for (size_t n = 0; n < source.nets.size(); ++n) {
    if (source.nets[n].connections.empty()) {
      continue;
    }
    if (!source_ids.emplace(endpoints(source.nets[n]), n).second) {
      throw std::invalid_argument("complete source has duplicate endpoint partitions");
    }
  }
  auto nets = source.nets;
  std::vector<bool> found(nets.size(), false);
  for (auto& n : nets) {
    n.wires.clear();
  }
  for (const auto& n : frame.nets) {
    if (n.connections.empty()) {
      continue;
    }
    auto it = source_ids.find(endpoints(n));
    if (it == source_ids.end() || found[it->second]) {
      throw std::invalid_argument("imported source connectivity changed before handoff");
    }
    found[it->second] = true;
    nets[it->second].wires = n.wires;
  }
  for (size_t n = 0; n < nets.size(); ++n) {
    if (!found[n] && nets[n].connections.size() > 1) {
      throw std::invalid_argument("imported source lost a multi-pin net");
    }
  }
  std::map<std::string, std::string> terminal_net;
  for (const auto& n : nets) {
    for (const auto& pin : n.connections) {
      if (pin.instance == "PIN") {
        if (!terminal_net.emplace(pin.pin, n.name).second) {
          throw std::invalid_argument("imported source port belongs to multiple nets");
        }
      }
    }
  }
  for (auto& t : frame.terminals) {
    if (auto it = terminal_net.find(t.name); it != terminal_net.end()) {
      t.net = it->second;
    }
  }
  frame.nets = std::move(nets);
}
void restore_imported_rows(ph::Floorplan& frame, const View& v) {
  if (v.original_row_frame) {
    frame.rows = v.original_row_frame->rows;
    frame.blockages = v.original_row_frame->blockages;
    const auto& cells = v.original_row_frame->physical_cells;
    frame.components.insert(frame.components.end(), cells.begin(), cells.end());
  }
}
}  // namespace
namespace place_impl {
ph::Floorplan blockage_frame(const View& v, bool routing) {
  // v.fp is a frame, with signal components deliberately removed. Bind only
  // the associated fixed components from the authoritative current cell view.
  ph::Floorplan result;
  if (routing && v.original_row_frame) {
    const auto& original = *v.original_row_frame;
    result.blockages = original.blockages;
    if (!original.routing_gaps.empty()) {
      result.blockages.push_back({false, {}, original.routing_gaps});
    }
  } else {
    result.blockages = v.fp.blockages;
  }
  std::set<std::string> bound;
  for (const auto& blockage : result.blockages) {
    if (blockage.component.empty() || !bound.insert(blockage.component).second) {
      continue;
    }
    const auto it = v.cell.find(blockage.component);
    if (it == v.cell.end()) {
      throw std::runtime_error("placement blockage associated component absent from current graph: " + blockage.component);
    }
    const auto& c = v.cells.at(it->second);
    result.components.push_back({c.name, c.macro, c.place});
  }
  return result;
}
}  // namespace place_impl
namespace {
color::Floorplan_coloring analyze_floorplan_colors(const View& v, const ph::Technology& tech, const std::vector<int>& scopes) {
  using Kind = color::Floorplan_kind;
  std::vector<color::Floorplan_node> nodes(v.design.node_x.size());
  std::vector<FloorplanPorts> roles(v.cells.size());
  for (size_t i = 0; i < nodes.size(); ++i) {
    nodes[i].kind = Kind::barrier;
  }
  for (size_t i = 0; i < v.cells.size(); ++i) {
    const auto& cell = v.cells[i];
    if (auto found = v.fp_ports.find(cell.macro); found != v.fp_ports.end()) {
      roles[i] = found->second;
    }
    if (gu::type_op_of(cell.node) == Ntype_op::Memory) {
      roles[i].input_allowlist = true;
      for (auto pin : cell.node.inp_sorted_pins()) {
        const auto offset = pin.get_port_id() % Ntype::Memory_port_stride;
        if (offset == 0 || offset == 3 || offset == 12) {  // address, data, whole-array data
          roles[i].data.insert(std::format("in_{}", pin.get_port_id()));
        } else if (offset == 2 || offset == 14) {  // clock and synchronous reset
          roles[i].controls.insert(std::format("in_{}", pin.get_port_id()));
        }
      }
    }
    nodes[i] = {cell.name, v.design.node_macro[i] ? Kind::macro : roles[i].kind, double(cell.place.width) * cell.place.height};
  }
  std::vector<std::pair<int, int>> edges;
  std::vector<std::vector<std::pair<int, int>>> input_nets(nodes.size());
  int net_id = 0;
  std::vector<std::vector<int>> backward(nodes.size()), forward(nodes.size());
  std::vector<int> controls;
  const auto pin_base = [](const std::string& pin) { return pin.substr(0, pin.find('[')); };
  const auto index = [&](const Endpoint& p) { return int(p.instance == "PIN" ? v.terminal_begin + v.terminal.at(p.pin) : v.cell.at(p.instance)); };
  for (const auto& [driver, sinks] : v.nets) {
    if (v.ignored.ignored[net_id++] || v.undirected_edges.contains(driver)) {
      continue;
    }
    const int from = index(driver);
    for (const auto& sink : sinks) {
      const int to = index(sink);
      backward[to].push_back(from);
      forward[from].push_back(to);
      if (sink.instance == "PIN") {
        continue;
      }
      const auto& p = roles[to];
      const auto base = pin_base(sink.pin);
      const auto& physical = tech.macros.at(v.cells[to].macro).pins.at(sink.pin);
      if (physical.use == "CLOCK" || p.controls.contains(base) || p.controls.contains(sink.pin)
          || (nodes[to].kind == Kind::barrier && p.kind == Kind::barrier)) {
        controls.push_back(from);
        continue;
      }
      if (!p.input_allowlist || p.data.contains(base) || p.data.contains(sink.pin)) {
        edges.emplace_back(from, to);
        if (nodes[to].kind == Kind::macro) {
          input_nets[to].emplace_back(from, net_id);
        }
      }
    }
  }
  // Constant ties may feed buffers or other combinational gates. Such paths
  // must not become shared-cone evidence merely because a buffer was retained.
  // Stop this propagation at every state element and macro: constant inputs
  // do not establish the value of stored state.
  std::vector<size_t> remaining;
  std::vector<int> constant;
  for (size_t n = 0; n < nodes.size(); ++n) {
    remaining.push_back(backward[n].size());
    if (n < roles.size() && roles[n].constant) {
      constant.push_back(n);
    }
  }
  while (!constant.empty()) {
    const int n = constant.back();
    constant.pop_back();
    for (int next : forward[n]) {
      if (--remaining[next] == 0 && nodes[next].kind == Kind::logic) {
        nodes[next].kind = Kind::barrier;
        constant.push_back(next);
      }
    }
  }
  std::vector<bool> seen(nodes.size());
  while (!controls.empty()) {
    const int n = controls.back();
    controls.pop_back();
    if (seen[n] || nodes[n].kind != Kind::logic) {
      continue;
    }
    seen[n] = true;
    nodes[n].kind = Kind::barrier;
    controls.insert(controls.end(), backward[n].begin(), backward[n].end());
  }
  for (size_t n = 0; n < nodes.size(); ++n) {
    for (const auto& [from, id] : input_nets[n]) {
      if (size_t(from) >= v.cells.size() || nodes[from].kind != Kind::barrier) {
        nodes[n].input_nets.push_back(id);
      }
    }
  }
  color::Floorplan_coloring preserved;
  if (v.frozen_centroids && v.placement_colors) {
    preserved.initial_memory_groups = v.fp_coloring.initial_memory_groups;
    preserved.merges_per_round = v.fp_coloring.merges_per_round;
    preserved.truncated_cones = v.fp_coloring.truncated_cones;
    preserved.owner.assign(nodes.size(), -1);
    for (const auto& name : v.frozen_color_names) {
      preserved.colors.push_back({name, {}, 0, 0});
    }
    for (size_t i = 0; i < v.cells.size(); ++i) {
      if (auto it = v.frozen_placement_owner.find(v.cells[i].name);
          it != v.frozen_placement_owner.end() && (nodes[i].kind == Kind::logic || nodes[i].kind == Kind::macro)) {
        preserved.owner[i] = it->second;
      }
    }
  }
  return color::floorplan_color(nodes, edges, v.frozen_centroids && v.placement_colors ? &preserved : nullptr,
                                {v.memory_colors, v.color_maximum * dp::detail::centroid_cell_area(v.design), scopes});
}
// A PIN-only net for a terminal no mapped net reaches (an unconnected input, or an
// output whose constant source has no tie cell: that net records the value).
ph::Net terminal_net(const View& v, const std::string& net, const std::string& terminal) {
  ph::Net n{net, {{"PIN", terminal}}};
  if (const auto it = v.logical_ties.find({"PIN", terminal}); it != v.logical_ties.end()) {
    n.tie = it->second;
  }
  return n;
}
// A separate single-pin net records each constant without creating a routable
// connection between unrelated loads. Top outputs use their terminal net above.
void append_cell_ties(ph::Floorplan& frame, const View& v, std::set<std::string>& names) {
  size_t serial = 0;
  for (const auto& [sink, value] : v.logical_ties) {
    if (sink.instance == "PIN") {
      continue;
    }
    std::string name;
    do {
      name = std::format("__lhd_tie_{}", serial++);
    } while (!names.insert(name).second);
    ph::Net net{name, {{sink.instance, sink.pin}}};
    net.tie = value;
    frame.nets.push_back(std::move(net));
  }
}
// The stable global route and exported DEF must agree on the identity of an internal net.
std::string handoff_net_name(const View& v, const Endpoint& driver, const std::vector<Endpoint>& sinks, size_t index, bool preserve_bus,
                             std::set<std::string>& names) {
  if (driver.instance == "PIN") {
    return driver.pin.str();  // terminal names are already reserved
  }
  auto name = std::format("net_{}", index);
  if (preserve_bus) {
    auto identity = v.bus_names.find(driver);
    for (auto it = sinks.begin(); identity == v.bus_names.end() && it != sinks.end(); ++it) {
      identity = v.bus_names.find(*it);
    }
    if (identity != v.bus_names.end()) {
      const auto candidate = std::format("{}[{}]", identity->second.bus, identity->second.bit);
      if (!names.contains(candidate)) {
        name = candidate;
      }
    }
  }
  const auto base = name;
  for (unsigned suffix = 1; !names.insert(name).second; ++suffix) {
    name = std::format("{}_{}", base, suffix);
  }
  return name;
}
// Timing and repair callbacks need the same connectivity as the placement
// objective. v.fp contains only the frame until final DEF export; v.nets owns
// the current mapped connectivity, including changes accepted by FP repair.
void snapshot_nets(ph::Floorplan& frame, const View& v, const Options* handoff = nullptr) {
  frame.nets.clear();
  frame.nets.reserve(v.nets.size());
  std::set<std::string> names;
  for (auto& terminal : frame.terminals) {
    names.insert(terminal.name);
    terminal.net.clear();
  }
  size_t serial = 0, index = 0;
  for (const auto& [driver, sinks] : v.nets) {
    auto name = driver.pin;
    if (handoff) {
      name = handoff_net_name(v, driver, sinks, index++, handoff->boundarypins.enabled, names);
    } else if (driver.instance != "PIN") {
      do {
        name = std::format("snapshot_net_{}", serial++);
      } while (!names.insert(name).second);
    }
    ph::Net net{name, {{driver.instance, driver.pin}}};
    for (const auto& sink : sinks) {
      net.connections.push_back({sink.instance, sink.pin});
    }
    for (const auto& endpoint : net.connections) {
      if (endpoint.instance == "PIN") {
        frame.terminals.at(v.terminal.at(endpoint.pin)).net = name;
      }
    }
    frame.nets.push_back(std::move(net));
  }
  append_cell_ties(frame, v, names);
  for (auto& terminal : frame.terminals) {
    if (terminal.net.empty()) {
      terminal.net = terminal.name;
      frame.nets.push_back(terminal_net(v, terminal.name, terminal.name));
    }
  }
}
}  // namespace
namespace place_impl {
// The view's frame with its current mapped nets and cell poses, as timing
// and repair callbacks receive a placement checkpoint.
void snapshot_frame(ph::Floorplan& frame, const Geometry_view& geometry) {
  const auto& v = geometry.view;
  frame = v.fp;
  snapshot_nets(frame, v);
  frame.components.clear();
  for (size_t i = 0; i < v.cells.size(); ++i) {
    const auto& c = v.cells[i];
    frame.components.push_back({c.name, c.macro, geometry.pose(i)});
  }
  restore_imported_rows(frame, v);
}
}  // namespace place_impl
namespace {
// Chunk assembly keeps the seed DEF's IO geometry when it installs worker poses.
bool prepare_handoff_pins(const ph::Technology& tech, ph::Floorplan& frame, const Options& options) {
  if (std::ranges::none_of(frame.terminals, movable_io)) {
    return false;
  }
  if (!options.io_layers.empty()) {
    frame.terminals = handoff_pins(tech, frame, options.io_layer_names(tech));
    return true;
  }
  const auto* profile = ph::detect_tech_profile(tech, ph::Tech_policy::power_grid);
  if (!profile || !imported_tracks(frame, profile->io_pin_layers[0], false).imported || !imported_tracks(frame, profile->io_pin_layers[1], true).imported) {
    return false;
  }
  frame.terminals = handoff_pins(tech, frame, profile->io_pin_layers[0], profile->io_pin_layers[1]);
  return true;
}
struct Clock_group_plan {
  std::vector<Centroid> centroids;  // one generated centroid per leaf group, members bound to nodes
  size_t leaves = 0, infeasible = 0, gate_members = 0, members = 0, fork_pairs = 0;
  double star_um = 0;
  Leaf_group_refine_stats refine;             // the leaf-pull rules (clock_leaf_pull_reach_um, _min, _max)
  std::array<size_t, 3> size_bands{0, 0, 0};  // groups of < 6, 6 to 30, > 30 flops after the rules
};
// The clock sink pins of each gating domain, keyed {root net, net}: the root is the source net above any installed PCRS
// buffer; the second key is the root again, or the actual leaf net when `by_leaf_net` (terminal legalization regroups by the
// installed leaves).
std::map<std::pair<size_t, size_t>, std::vector<int>> clock_domain_pins(const View& v, const dp::Design& d, const Options& options, bool by_leaf_net) {
  std::unordered_map<int, size_t> buffer_input;
  std::map<std::pair<size_t, size_t>, std::vector<int>> domain_pins;
  const auto source = [&](size_t net) { return d.pin2node[d.flat_net2pin[d.flat_net2pin_start[net]]]; };
  if (options.has_physical_clock_tree()) {
    for (size_t net = 0; net < v.ignored.clock_nets.size(); ++net) {
      if (!v.ignored.clock_nets[net]) {
        continue;
      }
      for (int k = d.flat_net2pin_start[net] + 1; k < d.flat_net2pin_start[net + 1]; ++k) {
        const int node = d.pin2node[d.flat_net2pin[k]];
        if (node < static_cast<int>(v.cells.size()) && v.cells[node].node.attr(attrs::pcrs_clock_buffer).has()) {
          buffer_input.emplace(node, net);
        }
      }
    }
  }
  for (size_t net = 0; net < v.ignored.clock_nets.size(); ++net) {
    if (!v.ignored.clock_nets[net]) {
      continue;
    }
    size_t root = net;
    auto upstream = buffer_input.find(source(root));
    for (size_t depth = 0; upstream != buffer_input.end(); ++depth) {
      if (depth >= buffer_input.size()) {
        throw std::runtime_error("cycle in published PCRS distribution");
      }
      root = upstream->second;
      upstream = buffer_input.find(source(root));
    }
    auto& pins = domain_pins[{root, by_leaf_net ? net : root}];
    pins.insert(pins.end(), d.flat_net2pin.begin() + d.flat_net2pin_start[net] + 1, d.flat_net2pin.begin() + d.flat_net2pin_start[net + 1]);
  }
  return domain_pins;
}
Clock_group_plan plan_clock_groups(const View& v, const dp::Design& d, const Options& options, const Clock_planning_model& model,
                                   const liberty::timing::Library& timing, const Clock_chunk_homes& homes, const std::map<Name, Name>& clock_inputs,
                                   const std::set<Name>& gates, bool installed_leaves, const std::unordered_map<int, Centroid_clock>& centroid_clock) {
  Clock_group_plan plan;
  std::vector<Clock_leaf_group> groups;
  const auto criticality = node_weight_criticality(d);
  // Recover the original gating domains through the installed distribution. A
  // timing round may regroup flops on different old leaves of the same gate.
  // Terminal legalization can run congestion-feedback GP after the last tree
  // rebuild. At that point the actual leaf net determines membership.
  const auto domain_pins = clock_domain_pins(v, d, options, installed_leaves);
  const auto source = [&](size_t net) { return d.pin2node[d.flat_net2pin[d.flat_net2pin_start[net]]]; };
  size_t domain_id = 0;
  const double dbu = model.limits.dbu_per_um;
  for (const auto& [group, pins] : domain_pins) {
    const auto root = group.first;
    const int source_node = source(root);
    const bool gate_source = v.discrete_gate_nets.contains(root) || (source_node < d.num_movable && gates.contains(v.cells.at(source_node).macro));
    const int gate = gate_source && source_node < d.num_movable && !d.legalization_fixed(source_node) ? source_node : -1;
    struct Domain {
      std::vector<int> nodes;
      std::vector<pcrs::Clock_sink> sinks;
    };
    std::map<std::pair<unsigned, double>, Domain> domains;
    for (const int pin : pins) {
      const int node = d.pin2node[pin];
      if (d.legalization_fixed(node) || d.node_macro[node]) {
        continue;
      }
      const auto& cell = v.cells.at(node);
      const auto clock = clock_inputs.find(cell.macro);
      if (clock == clock_inputs.end() || clock->second != v.pins.at(pin).pin) {
        continue;
      }
      const auto label = v.pins[pin].label();
      const auto& ck = timing.cells.at(cell.macro.str()).pins.at(clock->second.str());
      const double x = d.node_x[node], y = d.node_y[node];
      double cap = 0;
      for (unsigned t = 0; t < 2; ++t) {
        cap = std::max(cap, ck.capacitance_range_ff[t] ? (*ck.capacitance_range_ff[t])[1] : ck.capacitance_ff[t].value_or(0));
      }
      pcrs::Clock_sink sink{label, (x + d.pin_offset_x[pin]) / dbu, (y + d.pin_offset_y[pin]) / dbu, cap, false, ck.max_transition_ps.value_or(0)};
      std::string key;
      if (!homes.regions.empty()) {
        if (gu::Color_group::has(cell.node)) {
          key = gu::Color_group::text(cell.node);
        } else if (gu::Placement_block::has(cell.node)) {
          key = gu::Placement_block::text(cell.node);
        }
        sink.chunk = homes.locate(false, key, {x + .5 * d.node_size_x[node], y + .5 * d.node_size_y[node]});
      }
      // The decisions of an authored centroid are the same as the explicit inputs; an explicit input wins.
      const auto centroid = centroid_clock.find(node);
      if (const auto target = options.clock_arrival_targets.find(label); target != options.clock_arrival_targets.end()) {
        sink.insertion_ps = target->second.first.value_or(sink.insertion_ps);
        sink.wanted_ps = target->second.second;
      } else if (centroid != centroid_clock.end() && centroid->second.arrival_ps) {
        sink.wanted_ps = *centroid->second.arrival_ps;
      }
      std::pair<unsigned, double> target{};
      if (!installed_leaves) {
        const auto step = options.clock_leaf_schedule.find(label);
        std::optional<unsigned> requested;
        if (step != options.clock_leaf_schedule.end()) {
          requested = step->second;
        } else if (centroid != centroid_clock.end()) {
          requested = centroid->second.drive_steps;
        }
        target.first = options.clock_leaf_drive_steps;
        if (model.limits.balance) {
          if (requested) {
            sink.drive_steps = *requested;
          }
        } else {
          target.second = sink.wanted_ps;
          if (requested) {
            target.first = *requested;
          }
        }
        const auto delay = options.clock_leaf_delays_ps.find(label);
        sink.separate_leaf = delay != options.clock_leaf_delays_ps.end() && delay->second > 0;
      }
      auto& domain = domains[target];
      domain.nodes.push_back(node);
      domain.sinks.push_back(std::move(sink));
    }
    for (auto& [target, domain] : domains) {
      if (domain.nodes.size() < 2 && gate < 0) {
        continue;
      }
      if (installed_leaves) {
        const auto [left, right] = std::ranges::minmax_element(domain.sinks, {}, &pcrs::Clock_sink::x_um);
        const auto [bottom, top] = std::ranges::minmax_element(domain.sinks, {}, &pcrs::Clock_sink::y_um);
        const auto x = std::midpoint(left->x_um, right->x_um), y = std::midpoint(bottom->y_um, top->y_um);
        for (const auto& sink : domain.sinks) {
          plan.star_um += std::abs(sink.x_um - x) + std::abs(sink.y_um - y);
        }
        groups.push_back({gate, std::move(domain.nodes), domain_id++});
        continue;
      }
      auto limits = model.limits;
      limits.leaf_drive_steps = target.first;
      try {
        std::vector<pcrs::Clock_branch> leaves;
        if (gate >= 0 && domain.sinks.size() == pins.size() && !v.discrete_gate_nets.contains(root)) {
          const auto driver = model.gate_drivers.find(v.cells.at(gate).macro);
          if (driver != model.gate_drivers.end()) {
            leaves = pcrs::plan_gated_leaves(domain.sinks, driver->second, limits, options.clock_source_fanout);
          }
        }
        if (leaves.empty()) {
          leaves = pcrs::plan_clock_leaves(domain.sinks, model.drivers, limits);
        }
        for (const auto& branch : leaves) {
          std::vector<int> members;
          for (auto child : branch.children) {
            members.push_back(domain.nodes[child]);
            const auto& sink = domain.sinks[child];
            plan.star_um += std::abs(sink.x_um - branch.x_um) + std::abs(sink.y_um - branch.y_um);
          }
          groups.push_back({gate, std::move(members), domain_id});
        }
        ++domain_id;
      } catch (const pcrs::Clock_infeasible&) {
        ++plan.infeasible;
      } catch (const pcrs::Clock_drive_unavailable&) {
        ++plan.infeasible;
      }
    }
  }
  // The leaf-pull rules (opt-in): a far member leaves the pull, a small group joins its nearest neighbour of the domain.
  const Leaf_group_refine rule{
      .reach = options.clock_leaf_pull_reach_um * dbu, .min_flops = options.clock_leaf_pull_min, .max_flops = options.clock_leaf_pull_max};
  if (rule.active()) {
    std::vector<double> cx(d.num_movable), cy(d.num_movable);
    for (int i = 0; i < d.num_movable; ++i) {
      cx[i] = d.node_x[i] + .5 * d.node_size_x[i];
      cy[i] = d.node_y[i] + .5 * d.node_size_y[i];
    }
    plan.refine = refine_leaf_groups(groups, cx, cy, rule);
  }
  for (const auto& group : groups) {
    ++plan.size_bands[group.members.size() < 6 ? 0 : group.members.size() <= 30 ? 1 : 2];
  }
  plan.leaves = groups.size();
  // The same gate drives every leaf of its distribution, so it counts once over them: an equal share of its area in each leaf,
  // singleton leaves included. A flop that sits on a critical data path counts less, so the leaf does not drag it from the data.
  std::unordered_map<int, size_t> gate_leaves;
  for (const auto& group : groups) {
    if (group.gate >= 0 && !group.members.empty()) {
      ++gate_leaves[group.gate];
    }
  }
  // A discrete gate and its latch sit at one fork of the clock and keep their edge there; they are one centroid, and the gate
  // gives half of its area to it (the other half goes to its leaf groups) so that its shares still add up to one.
  std::unordered_set<int> forked;
  std::unordered_map<int, size_t> latch_forks;
  for (const auto& [gate, latch] : v.discrete_gate_pairs) {
    if (gate < d.num_movable && latch < d.num_movable && !d.legalization_fixed(gate) && !d.legalization_fixed(latch) && gate != latch) {
      forked.insert(gate);
      ++latch_forks[latch];
    }
  }
  for (const auto& group : groups) {
    if (group.members.empty() || group.members.size() + (group.gate >= 0) < 2) {
      continue;
    }
    Centroid c;
    c.id = "pcrs:" + std::to_string(*std::ranges::min_element(group.members));
    c.generated = true;
    c.origin = "pcrs";
    c.strength = options.clock_leaf_pull;
    if (options.clock_after_gr && !installed_leaves) {
      // H-tree endpoints are the centres of the recursively bisected clock region. Associate
      // each predicted leaf with the closest endpoint before the real clock exists.
      int cols = 1, rows = 1;
      const auto& box = d.layout;
      while (size_t(cols * rows) < groups.size()) {
        if ((box.xh - box.xl) / cols >= (box.yh - box.yl) / rows) {
          cols *= 2;
        } else {
          rows *= 2;
        }
      }
      double x = 0, y = 0;
      for (int n : group.members) {
        x += d.node_x[n] + .5 * d.node_size_x[n];
        y += d.node_y[n] + .5 * d.node_size_y[n];
      }
      const double dx = (box.xh - box.xl) / cols, dy = (box.yh - box.yl) / rows;
      const int col = std::clamp(int((x / group.members.size() - box.xl) / dx), 0, cols - 1);
      const int row = std::clamp(int((y / group.members.size() - box.yl) / dy), 0, rows - 1);
      c.position = Centroid_position_mode::at;
      c.x_um = (box.xl + (col + .5) * dx) / dbu;
      c.y_um = (box.yl + (row + .5) * dy) / dbu;
      if (const auto& hist = options.legroute_options.history) {
        double fx = 0, fy = 0;
        unsigned seen = 0;
        for (int n : group.members) {
          if (const auto at = hist->flop_targets.find(v.cells[n].name.str()); at != hist->flop_targets.end()) {
            fx += at->second.first;
            fy += at->second.second;
            ++seen;
          }
        }
        if (seen) {
          c.x_um = std::clamp(fx / seen, box.xl, box.xh) / dbu;
          c.y_um = std::clamp(fy / seen, box.yl, box.yh) / dbu;
        }
      }
    }
    for (const int node : group.members) {
      Centroid_member m;
      m.node = node;
      m.share = 1 / std::max(1., criticality.at(node));
      c.members.push_back(m);
    }
    plan.members += group.members.size();
    if (group.gate >= 0) {
      Centroid_member m;
      m.node = group.gate;
      m.share = (forked.contains(group.gate) ? .5 : 1.) / static_cast<double>(gate_leaves.at(group.gate));
      c.members.push_back(m);
      plan.gate_members += 1;
    }
    plan.centroids.push_back(std::move(c));
  }
  for (const auto& [gate, latch] : v.discrete_gate_pairs) {
    if (!forked.contains(gate)) {
      continue;
    }
    Centroid c;
    c.id = "pcrs:fork:" + std::to_string(gate);
    c.generated = true;
    c.origin = "pcrs";
    c.strength = options.clock_leaf_pull;
    Centroid_member g, l;
    g.node = gate;
    g.share = gate_leaves.contains(gate) ? .5 : 1.;
    l.node = latch;
    l.share = 1. / static_cast<double>(latch_forks.at(latch));
    c.members = {g, l};
    plan.fork_pairs += 1;
    plan.centroids.push_back(std::move(c));
  }
  return plan;
}
// The early gate pull (synth.clock.tree.gate_pull): one generated centroid per clock gate, from the netlist and not from
// positions: the gate (an ICG, or a discrete gate with its latch) and the flops its output clocks. A gate with more than
// clock_gate_pull_max flops forms none. Counts for the report: gates, members, skipped (too large), size bands.
struct Gate_group_plan {
  std::vector<Centroid> centroids;
  size_t gates = 0, members = 0, skipped = 0, latches = 0, skipped_flops = 0;
  std::array<size_t, 4> size_bands{0, 0, 0, 0};  // gates with <= 8, 9 to 30, 31 to 100, > 100 flops
};
Gate_group_plan plan_gate_groups(const View& v, const dp::Design& d, const Options& options, const std::map<Name, Name>& clock_inputs,
                                 const std::set<Name>& gates) {
  Gate_group_plan plan;
  const auto source = [&](size_t net) { return d.pin2node[d.flat_net2pin[d.flat_net2pin_start[net]]]; };
  std::unordered_map<int, std::vector<int>> latches;
  for (const auto& [gate, latch] : v.discrete_gate_pairs) {
    if (gate < d.num_movable && latch < d.num_movable && gate != latch && !d.legalization_fixed(latch)) {
      latches[gate].push_back(latch);
    }
  }
  for (const auto& [key, pins] : clock_domain_pins(v, d, options, false)) {
    const size_t root = key.first;
    const int gate = source(root);
    if (gate >= d.num_movable || d.legalization_fixed(gate) || !(v.discrete_gate_nets.contains(root) || gates.contains(v.cells.at(gate).macro))) {
      continue;
    }
    std::vector<int> flops;
    for (const int pin : pins) {
      const int node = d.pin2node[pin];
      if (node >= d.num_movable || d.legalization_fixed(node) || d.node_macro[node]) {
        continue;
      }
      const auto clock = clock_inputs.find(v.cells.at(node).macro);
      if (clock != clock_inputs.end() && clock->second == v.pins.at(pin).pin) {
        flops.push_back(node);
      }
    }
    if (flops.empty()) {
      continue;
    }
    std::ranges::sort(flops);
    flops.erase(std::unique(flops.begin(), flops.end()), flops.end());
    const size_t n = flops.size();
    ++plan.size_bands[n <= 8 ? 0 : n <= 30 ? 1 : n <= 100 ? 2 : 3];
    if (options.clock_gate_pull_max > 0 && n > options.clock_gate_pull_max) {
      ++plan.skipped;
      plan.skipped_flops += n;
      continue;
    }
    Centroid c;
    c.id = "gate:" + std::to_string(gate);
    c.generated = true;
    c.origin = "gate";
    c.strength = options.clock_gate_pull;
    const auto add = [&c](int node) {
      Centroid_member m;
      m.node = node;
      c.members.push_back(std::move(m));
    };
    for (const int node : flops) {
      add(node);
    }
    add(gate);
    if (const auto found = latches.find(gate); found != latches.end()) {
      for (const int latch : found->second) {
        if (!std::ranges::binary_search(flops, latch)) {
          add(latch);
          ++plan.latches;
        }
      }
    }
    ++plan.gates;
    plan.members += n;
    plan.centroids.push_back(std::move(c));
  }
  return plan;
}
// The centroid records of one placement stage: the authored ones (placement hints) and those a tool generates each round, bound
// to this stage's nodes and turned into the native placer's cohesion groups. `fixed` holds the groups that are not records.
struct Centroid_stage {
  Centroid_set set;
  std::vector<dp::CohesionGroup> fixed;
  double base = 1;  // the coefficient the group weights are relative to (control.cohesion_weight * dbu)
  double dbu = 1, default_strength = 0;
  View* view = nullptr;
  std::unordered_map<std::string, int> by_name;  // built on first use: the one name -> node map of this stage
  Centroid_compiled last;                        // the latest compile, for the report
  bool active() const { return !set.empty(); }
  // New authored records (a GUI edit). The generated ones are kept: the next round regroups them around what is authored.
  void reload(const Centroid_set& authored) {
    set.reload_authored(authored, [this](const std::string& name) { return resolve(name); });
    rebuild_clock();
  }
  std::unordered_map<int, Centroid_clock> clock_nodes;  // node -> the clock decisions of the authored centroid that holds it
  void rebuild_clock() {
    clock_nodes.clear();
    for (const auto& [member, clock] : set.clock_leaves()) {
      if (const int node = member.node >= 0 ? member.node : resolve(member.name); node >= 0) {
        clock_nodes.emplace(node, clock);
      }
    }
  }
  int resolve(const std::string& name) {
    if (by_name.empty() && view) {
      by_name.reserve(view->cells.size());
      for (size_t i = 0; i < view->cells.size(); ++i) {
        by_name.emplace(gu::logical_hier_name(view->cells[i].name, true), static_cast<int>(i));
      }
    }
    const auto it = by_name.find(name);
    return it == by_name.end() ? -1 : it->second;
  }
  std::vector<dp::CohesionGroup> groups(const dp::Design& d) {
    Centroid_compile_options o;
    o.dbu = dbu;
    o.default_strength = default_strength;
    o.resolve = [this](const std::string& name) { return resolve(name); };
    last = compile_centroids(set, d, o);
    if (view) {
      constexpr size_t kViewLimit = 4000;  // a page with more circles than this is not readable
      view->centroid_view.clear();
      for (const auto& r : last.results) {
        if (r.group < 0 || r.id.starts_with("color:") || view->centroid_view.size() >= kViewLimit) {
          continue;
        }
        view->centroid_view.push_back({r.id, last.groups[static_cast<size_t>(r.group)].nodes});
      }
    }
    auto out = fixed;
    for (auto g : last.groups) {
      g.weight /= base;
      out.push_back(std::move(g));
    }
    last.groups.clear();
    return out;
  }
};
}  // namespace
namespace place_impl {
// Native GP takes lower-left origin bounds. Rebuild them in the new array
// order whenever cells are rebound, including after optimization edits.
static size_t fence_chunk_origins(View& v, bool project) {
  if (!v.partitioned()) {
    return 0;
  }
  const auto& homes = *v.chunk_homes;
  auto& d = v.design;
  const auto& l = d.layout;
  const auto membership = chunk_membership(v, homes);
  size_t count = 0;
  for (size_t i = 0; i < size_t(d.num_movable) && i < v.cells.size(); ++i) {
    if (membership[i].empty()) {
      continue;
    }
    const auto box = chunk_fence_box(v, homes, i, membership[i]);
    if (!box) {
      continue;
    }
    if (d.node_boxes.empty()) {
      d.node_boxes.assign(d.node_x.size(), {double(l.xl), double(l.yl), double(l.xh), double(l.yh)});
    }
    d.node_boxes[i] = *box;
    if (project) {
      d.node_x[i] = std::clamp(d.node_x[i], box->xl, box->xh);
      d.node_y[i] = std::clamp(d.node_y[i], box->yl, box->yh);
    }
    ++count;
  }
  return count;
}
// The router plan proposes moves out of full tiles. One that leads out of the home of its cell would be dropped later.
static void keep_moves_home(const dp::Design& d, Legroute_options& options) {
  if (d.node_boxes.empty()) {
    return;
  }
  options.move_allowed = [boxes = std::make_shared<const std::vector<dp::PositionBox>>(d.node_boxes)](size_t c, int64_t x, int64_t y) {
    if (c >= boxes->size()) {  // a buffer that is only planned
      return true;
    }
    const auto& b = (*boxes)[c];
    return double(x) >= b.xl && double(x) <= b.xh && double(y) >= b.yl && double(y) <= b.yh;
  };
}
// Local STA ends at each cut, so an apparently fast segment may be
// critical on the chip. Retain a modest pull toward its fixed track even
// when pin-based timing resets ordinary net weights. Never compound it.
void weight_crossings(const View& v, std::vector<double>& weights) {
  for (auto i : v.crossing_nets) {
    weights.at(i) = std::max(weights.at(i), v.crossing_weight);
  }
}

void make_arrays(View& v, const ph::Technology& tech) {
  v.design = {};
  // Pin offsets below are built in each cell's current orientation, and the
  // native set_orientation() composes from node_orientation (empty means N).
  // Record every non-N cell, CORE row flips included, so a later orientation
  // install (sat_install, H2D fixed poses) never flips an offset twice.
  const bool oriented
      = v.native_orientations || std::any_of(v.cells.begin(), v.cells.end(), [](const auto& c) { return c.place.orientation != Orientation::N; });
  auto& d = v.design;
  const auto& rows = v.fp.rows;
  // Integer DBU row pitch, as validate_rows and check_legality use.
  const auto rh = std::llround(tech.sites.at(rows.front().site).height * tech.dbu);
  d.layout = {double(rows.front().x),     double(rows.front().y),    double(rows.front().x + rows.front().count * rows.front().step),
              double(rows.back().y + rh), double(rows.front().step), double(rh)};
  select_pdn_level(v, tech);
  std::tie(v.plan_pad_x, v.plan_pad_y) = plan_pad(v, v.channel_x, v.channel_y);
  std::stable_sort(v.cells.begin(), v.cells.end(), [](const auto& a, const auto& b) {
    const auto movable = [](const auto& c) { return !c.locked && c.place.status != Status::FIXED && c.place.status != Status::LOCKED; };
    if (movable(a) != movable(b)) {
      return movable(a);
    }
    return a.name < b.name;
  });
  v.cell.clear();
  for (const auto& c : v.cells) {
    if (!v.cell.emplace(c.name, d.node_x.size()).second) {
      throw std::runtime_error("duplicate physical instance name: " + c.name);
    }
    d.node_x.push_back(c.place.x);
    d.node_y.push_back(c.place.y);
    d.node_size_x.push_back(c.place.width);
    d.node_size_y.push_back(c.place.height);
    d.node_legalize_last.push_back(v.constant_masters.contains(c.macro));
    const bool standard = tech.macros.at(c.macro).klass.starts_with("CORE");
    // A soft block (LEF CLASS BLOCK SOFT) is a movable area of cells: not a
    // native macro (no macro legalization, halo or rigid/alignment terms) and
    // not inflatable; its pins and full area enter wirelength and density.
    const bool soft = ph::soft_block(tech.macros.at(c.macro));
    const auto [blocked_h, blocked_v] = standard ? std::pair{0., 0.} : lef_track_capacity(tech, tech.macros.at(c.macro).blocked_layers);
    d.node_blocked_capacity_h.push_back(blocked_h);
    d.node_blocked_capacity_v.push_back(blocked_v);
    const auto mask = ph::placement_mask({c.name, c.macro, c.place}, tech);
    d.node_placement_mask.push_back(mask == ph::Placement_mask::none   ? dp::PlacementMask::none
                                    : mask == ph::Placement_mask::soft ? dp::PlacementMask::soft
                                                                       : dp::PlacementMask::hard);
    d.node_macro.push_back(!standard && !soft);
    d.node_inflatable.push_back(standard);
    // Movable hard macros take the planning pad (halo or half the channel); fixed ones keep only the halo,
    // so standard cells may use the channel once the macro frame is fixed.
    const bool planned = !c.locked && c.place.status != Status::FIXED && c.place.status != Status::LOCKED;
    d.node_halo_x.push_back(standard || soft || mask != ph::Placement_mask::none ? 0 : planned ? std::max(v.halo_x, v.plan_pad_x) : v.halo_x);
    d.node_halo_y.push_back(standard || soft || mask != ph::Placement_mask::none ? 0 : planned ? std::max(v.halo_y, v.plan_pad_y) : v.halo_y);
    if (oriented) {
      d.node_orientation.push_back(native_orientation(c.place.orientation));
    }
    if (!c.locked && c.place.status != Status::FIXED && c.place.status != Status::LOCKED) {
      ++d.num_movable;
    }
  }
  // In the macro solve, give congested colors a lower effective density
  // while the memories can still move. Accumulate each color's allowance
  // independently and charge whole sites. The final solve rebuilds these
  // cells from their physical dimensions and the new macro locations.
  if (v.macro_reserve > 0 && !(v.calibration->prior.empty() && v.calibration->roomy.empty())) {
    std::map<std::string, double> credit;
    unsigned padded = 0;
    const double site = rows.front().step;
    for (int i = 0; i < d.num_movable; ++i) {
      if (!d.node_inflatable[i] || d.node_size_x[i] + 2 * site > rows.front().count * site) {
        continue;
      }
      const auto name = v.cells[i].name.str();
      const auto pressure = v.calibration->spread(name);
      if (pressure <= 0) {
        continue;
      }
      auto& available = credit[v.calibration->owners.at(name)];
      available += v.macro_reserve * pressure * d.node_size_x[i] * d.node_size_y[i];
      const double charge = 2 * site * d.node_size_y[i];
      if (available >= charge) {
        available -= charge;
        d.node_halo_x[i] = site;
        ++padded;
      }
    }
    std::fprintf(stderr, "macro replan: density reserve up to %.2f%% in %zu colors, %u temporarily padded cells\n", 100 * v.macro_reserve, credit.size(),
                 padded);
  }
  // One site per side at previously difficult pins. Limit the total
  // temporary GP charge to 1% of movable logic. Physical sizes never change.
  if (v.calibration && (!v.calibration->escapes.empty() || !v.calibration->roomy.empty()) && !v.native_orientations && v.macro_reserve == 0) {
    double budget = 0;
    std::vector<std::pair<double, int>> hot;
    for (int i = 0; i < d.num_movable; ++i) {
      if (!d.node_inflatable[i]) {
        continue;
      }
      budget += .01 * d.node_size_x[i] * d.node_size_y[i];
      const auto name = v.cells[i].name.str();
      if (v.calibration->wants_room(name)) {
        const auto pressure = v.calibration->spread(name);
        if (pressure > .05) {
          hot.emplace_back(-pressure, i);
        }
      }
    }
    std::ranges::sort(hot);
    unsigned padded = 0;
    for (auto [score, i] : hot) {
      const double charge = 2 * rows.front().step * d.node_size_y[i];
      if (charge <= budget && d.node_size_x[i] + 2 * rows.front().step <= rows.front().count * rows.front().step) {
        d.node_halo_x[i] = rows.front().step;
        budget -= charge;
        ++padded;
      }
    }
    v.calibration->padded = std::max(v.calibration->padded, padded);
  }
  std::vector<ph::Rect> fixed_occupancy;
  for (size_t i = 0; i < v.cells.size(); ++i) {
    const auto& c = v.cells[i];
    if ((c.place.status == Status::FIXED || c.place.status == Status::LOCKED) && d.placement_mask(i) != dp::PlacementMask::soft
        && !ph::soft_block(tech.macros.at(c.macro))) {
      fixed_occupancy.push_back({d.node_x[i] - d.node_halo_x[i], d.node_y[i] - d.node_halo_y[i], d.node_x[i] + d.node_size_x[i] + d.node_halo_x[i],
                                 d.node_y[i] + d.node_size_y[i] + d.node_halo_y[i]});
    }
  }
  const ph::Rect domain{d.layout.xl, d.layout.yl, d.layout.xh, d.layout.yh};
  auto frame = blockage_frame(v);
  const auto routing = v.original_row_frame ? ph::placement_exclusions(blockage_frame(v, true), domain) : ph::placement_exclusions(frame, domain);
  for (const auto& exclusion : routing) {
    if (exclusion.kind != ph::Placement_mask::hard) {
      continue;
    }
    const auto& r = exclusion.rect;
    d.routing_exclusions.push_back({r.xl, r.yl, r.xh, r.yh});
  }
  for (const auto& c : v.cells) {
    if (ph::placement_mask({c.name, c.macro, c.place}, tech) != ph::Placement_mask::hard) {
      continue;
    }
    d.routing_exclusions.push_back({double(c.place.x), double(c.place.y), double(c.place.x + c.place.width), double(c.place.y + c.place.height)});
  }
  // Add the asymmetric part after computing metal exclusions. Subtracting fixed
  // occupancy below also removes the symmetric halo already charged to density.
  for (const auto& [name, margin] : v.macro_halos) {
    const auto& a = v.cells.at(v.cell.at(name)).place;
    const ph::Rect body{double(a.x), double(a.y), double(a.x + a.width), double(a.y + a.height)};
    frame.blockages.push_back({false, {}, {margin.expand(body)}});
  }
  for (const auto& exclusion : ph::placement_exclusions(frame, domain, fixed_occupancy)) {
    const auto& r = exclusion.rect;
    d.node_x.push_back(r.xl);
    d.node_y.push_back(r.yl);
    d.node_size_x.push_back(r.xh - r.xl);
    d.node_size_y.push_back(r.yh - r.yl);
    d.node_legalize_last.push_back(0);
    d.node_blocked_capacity_h.push_back(0);
    d.node_blocked_capacity_v.push_back(0);
    d.node_macro.push_back(1);
    d.node_placement_mask.push_back(exclusion.kind == ph::Placement_mask::soft ? dp::PlacementMask::soft : dp::PlacementMask::hard);
    d.node_inflatable.push_back(0);
    d.node_halo_x.push_back(0);
    d.node_halo_y.push_back(0);
    if (oriented) {
      d.node_orientation.push_back(dp::Orientation::N);
    }
  }
  v.terminal_begin = d.node_x.size();
  for (size_t i = 0; i < v.fp.terminals.size(); ++i) {
    const auto& p = v.fp.terminals[i];
    v.terminal[p.name] = i;
    d.node_x.push_back(p.x);
    d.node_y.push_back(p.y);
    d.node_size_x.push_back(0);
    d.node_size_y.push_back(0);
    d.node_legalize_last.push_back(0);
    d.node_blocked_capacity_h.push_back(0);
    d.node_blocked_capacity_v.push_back(0);
    d.node_macro.push_back(0);
    d.node_placement_mask.push_back(dp::PlacementMask::none);
    d.node_inflatable.push_back(0);
    d.node_halo_x.push_back(0);
    d.node_halo_y.push_back(0);
    if (oriented) {
      d.node_orientation.push_back(dp::Orientation::N);
    }
  }
  if (v.align_macros) {
    d.node_align_class.assign(d.node_x.size(), -1);
    std::map<std::pair<std::string, std::string>, int> classes;
    for (const auto& c : v.cells) {
      const auto owner = v.cohesion_owners.find(c.name);
      const int i = v.cell.at(c.name);
      if (d.node_macro[i] && (v.global_macro_alignment || owner != v.cohesion_owners.end())) {
        const auto [it, inserted] = classes.try_emplace({c.macro, v.global_macro_alignment ? std::string{} : owner->second.str()}, classes.size());
        (void)inserted;
        d.node_align_class[i] = it->second;
      }
    }
  }
  if (v.hierarchy_snap) {
    std::vector<std::string> names(d.node_x.size());
    std::vector<std::pair<double, double>> sizes(d.node_x.size());
    for (size_t i = 0; i < v.cells.size(); ++i) {
      names[i] = v.cells[i].name;
      sizes[i] = {d.node_size_x[i], d.node_size_y[i]};
    }
    // Floorplan blockage rectangles occupy macro-sized sites but have no
    // logical instance or hierarchy. Keep those obstacles out of snap groups.
    auto hierarchy_macros = d.node_macro;
    for (size_t i = 0; i < hierarchy_macros.size(); ++i) {
      if (i >= v.cells.size() || d.placement_mask(i) != dp::PlacementMask::none) {
        hierarchy_macros[i] = 0;
      }
    }
    d.node_snap_class = hierarchy_macro_classes(names, sizes, hierarchy_macros, d.num_movable);
  }
  if (!v.cohesion_owners.empty()) {
    std::map<std::string, std::vector<int>> groups;
    for (const auto& c : v.cells) {
      if (auto found = v.cohesion_owners.find(c.name); found != v.cohesion_owners.end()) {
        groups[found->second].push_back(static_cast<int>(v.cell.at(c.name)));
      }
    }
    // Each synthesis color is a generated centroid: floating, every member at its full area. The pull is the stage base
    // coefficient (v.cohesion_pull) itself, so a group weight of one reproduces the plain color cohesion exactly.
    Centroid_set colors;
    for (auto& [name, members] : groups) {
      if (members.size() < 2) {
        continue;
      }
      Centroid c;
      c.id = "color:" + name;
      c.generated = true;
      c.origin = "color";
      for (const int node : members) {
        Centroid_member m;
        m.node = node;
        c.members.push_back(m);
      }
      colors.add(std::move(c));
    }
    Centroid_compile_options compile;
    compile.dbu = 1;
    compile.default_strength = v.cohesion_pull > 0 ? 1 : 0;
    auto compiled = compile_centroids(colors, d, compile);
    d.cohesion_groups.insert(d.cohesion_groups.end(), std::make_move_iterator(compiled.groups.begin()), std::make_move_iterator(compiled.groups.end()));
  }
  v.color_groups = d.cohesion_groups.size();
  ph::Floorplan connectivity;
  for (const auto& c : v.cells) {
    connectivity.components.push_back({c.name, c.macro, c.place});
    if (gu::type_op_of(c.node) == Ntype_op::Memory) {
      for (auto pin : c.node.inp_sorted_pins()) {
        const auto port = pin.get_port_id() % Ntype::Memory_port_stride;
        if (port == 2 || port == 14) {
          v.prects.controls[c.macro].insert(std::format("in_{}", pin.get_port_id()));
        }
      }
    }
  }
  for (const auto& [driver, sinks] : v.nets) {
    ph::Net net{{}, {{driver.instance, driver.pin}}};
    for (const auto& sink : sinks) {
      net.connections.push_back({sink.instance, sink.pin});
    }
    connectivity.nets.push_back(std::move(net));
  }
  v.ignored = prects_networks(tech, connectivity, v.prects);
  v.discrete_gate_nets.clear();
  if (v.anchor_technology) {
    v.discrete_gate_pairs.clear();
    for (const auto& gate : pcrs::discrete_gate_paths(connectivity, v.anchor_technology->cells, v.ignored.clock_nets).gates) {
      v.discrete_gate_nets.insert(gate.output_net);
      const auto from = v.cell.find(Name(gate.instance)), latch = v.cell.find(Name(gate.latch));
      if (from != v.cell.end() && latch != v.cell.end()) {
        v.discrete_gate_pairs.emplace_back(static_cast<int>(from->second), static_cast<int>(latch->second));
      }
    }
  }
  v.pins.clear();
  v.drivers.clear();
  v.crossing_nets.clear();
  uint64_t rc_layout_hash = hash_text("physical-pin-layout-v1");
  v.rc_pin_types.clear();
  for (const auto& [driver, sinks] : v.nets) {
    v.drivers.push_back(driver);
    auto append = [&](const Endpoint& e) {
      v.pins.push_back(e);
      // Bind stable content identities once at the design boundary. RC sees
      // only these numbers and dense pin IDs, never endpoint labels.
      for (const auto part : {e.instance.view(), e.pin.view()}) {
        rc_layout_hash = hash_util::combine64(rc_layout_hash, part.size());
        rc_layout_hash = hash_text(part, rc_layout_hash);
      }
      v.rc_pin_types.push_back(0);
      d.flat_net2pin.push_back(d.pin2node.size());
      if (e.instance == "PIN") {
        d.pin2node.push_back(v.terminal_begin + v.terminal.at(e.pin));
        d.pin_offset_x.push_back(0);
        d.pin_offset_y.push_back(0);
      } else {
        const auto index = v.cell.at(e.instance);
        const auto& c = v.cells[index];
        v.rc_pin_types.back() = hash_text(e.pin.view(), hash_text(c.macro));
        const auto [x, y] = placement_pin_offset(tech.macros.at(c.macro), e.pin, c.place.orientation, tech.dbu);
        d.pin2node.push_back(index);
        d.pin_offset_x.push_back(x);
        d.pin_offset_y.push_back(y);
      }
    };
    append(driver);
    for (const auto& sink : sinks) {
      append(sink);
    }
    d.flat_net2pin_start.push_back(d.pin2node.size());
    const auto key = driver.label();
    const auto weight = v.weights.contains(key) ? v.weights.at(key) : 1;
    if (!std::isfinite(weight) || weight <= 0 || weight > max_net_weight) {
      throw std::invalid_argument("invalid physical net weight");
    }
    d.net_weights.push_back(weight);
    // Pre-CTS nets remain in DEF/STA, but have no placement edges. A reset or rail tree's nets (reset_tree.hpp) keep theirs:
    // the tree bounds each of them to its fanout, and without them its buffers would sit wherever the density pushes them.
    // They stay out of repair and criticality. The same holds for the nets of an installed PCRS clock tree, in the rounds
    // after it is built: a clock buffer with no edge drifts with the density alone.
    const auto clock_buffer = [&](const Endpoint& e) {
      if (!v.clock_tree_nets || e.instance == "PIN") {
        return false;
      }
      const auto it = v.cell.find(e.instance);
      return it != v.cell.end() && v.cells[it->second].node.attr(attrs::pcrs_clock_buffer).has();
    };
    // Synthesis can already have buffered a local clock branch. PCRS builds its
    // tree from these locations. With both clock pins masked, density alone
    // places the source and PCRS can plan hundreds of microns of needless wire.
    const auto net_id = v.drivers.size() - 1;
    const auto mapped_clock_leaf = [&] {
      if (!v.mapped_clock_leaf_fanout || sinks.size() > v.mapped_clock_leaf_fanout || !v.ignored.clock_nets[net_id] || driver.instance == "PIN"
          || v.undirected_edges.contains(driver)) {
        return false;
      }
      const auto& master = v.cells[v.cell.at(driver.instance)].macro;
      const auto links = v.prects.links.find(master);
      return links != v.prects.links.end() && !v.prects.clocks.contains(master)
             && std::ranges::any_of(links->second, [&](const auto& link) { return link.second == driver.pin.view(); });
    };
    // A gate that clocks only hard macros has no flops to be grouped with (plan_gate_groups). Its net keeps its edge, so the
    // gate stays at the macros.
    const auto macro_clock = [&] {
      return v.ignored.clock_nets[net_id] && driver.instance != "PIN" && !v.undirected_edges.contains(driver) && std::ranges::all_of(sinks, [&](const auto& s) {
               return s.instance != "PIN" && ph::hard_macro(tech.macros.at(v.cells[v.cell.at(s.instance)].macro));
             });
    };
    const bool tree = mapped_clock_leaf() || macro_clock() || is_reset_tree_buffer(driver.instance) || clock_buffer(driver)
                      || std::any_of(sinks.begin(), sinks.end(), [&](const auto& s) { return is_reset_tree_buffer(s.instance) || clock_buffer(s); });
    d.net_mask.push_back((tree || !v.ignored.ignored[net_id]) && !sinks.empty());
    if (!v.crossing_pins.empty() && d.net_mask.back() && !v.ignored.clock_nets[net_id]) {
      const auto crosses = [&](const Endpoint& e) { return e.instance == "PIN" && v.crossing_pins.contains(e.pin); };
      if (crosses(driver) || std::ranges::any_of(sinks, crosses)) {
        v.crossing_nets.push_back(net_id);
      }
    }
    rc_layout_hash = hash_util::combine64(rc_layout_hash, v.pins.size());
  }
  if (v.pins.size() > std::numeric_limits<Rc_pin_id>::max()) {
    throw std::invalid_argument("too many physical pins");
  }
  v.rc_layout = std::make_shared<const Rc_layout>(Rc_layout{v.pins.size(), rc_layout_hash});
  weight_crossings(v, d.net_weights);
  d.build_maps();
  if (v.centroids) {
    std::vector<std::string> paths, masters;
    for (const auto& c : v.cells) {
      paths.push_back(original_hierarchy_path(c.name));
      masters.push_back(c.macro);
    }
    paths.resize(d.node_x.size());
    masters.resize(d.node_x.size());
    d.node_centroid_color.assign(d.node_x.size(), -1);
    d.centroid_node_area.resize(d.node_x.size());
    for (size_t i = 0; i < d.node_x.size(); ++i) {
      d.centroid_node_area[i] = d.node_size_x[i] * d.node_size_y[i];
    }
    std::map<std::string, int> colors;
    if (v.frozen_centroids) {
      d.centroid_color_names = v.frozen_color_names;
      for (size_t i = 0; i < d.centroid_color_names.size(); ++i) {
        colors.emplace(d.centroid_color_names[i], i);
      }
    }
    for (size_t i = 0; !v.placement_colors && i < v.cells.size(); ++i) {
      if (gu::Color_group::has(v.cells[i].node)) {
        auto key = std::string(gu::Color_group::text(v.cells[i].node));
        const auto [it, added] = colors.try_emplace(key, colors.size());
        if (added) {
          d.centroid_color_names.push_back(key);
        }
        d.node_centroid_color[i] = it->second;
      }
    }
    if (v.frozen_centroids) {
      d.centroid_groups = *v.frozen_centroids;
      for (size_t g = 0; g < d.centroid_groups.size(); ++g) {
        auto& nodes = d.centroid_groups[g].nodes;
        nodes.clear();
        for (const auto& name : v.frozen_members.at(g)) {
          if (auto it = v.cell.find(name); it != v.cell.end()) {
            nodes.push_back(it->second);
          }
        }
      }
      v.hierarchy_centroids = v.frozen_hierarchy_centroids;
    } else {
      d.centroid_groups = dp::detail::centroid_candidates(d, paths, masters, v.centroid_minimum, v.centroid_min_copies, v.centroid_min_macros);
      v.hierarchy_centroids = d.centroid_groups.size();
      if (d.centroid_groups.empty()) {
        // fp=auto (or fp=true) asked for a floorplan, but no repeated hierarchy copy passes the stage's own filters, so it runs
        // as a plain global placement: no centroid to plan and no macro grouped. Say so instead of looking like a stuck plan.
        livehd::diag::outcome("pass.place", "fp-no-candidates", "progress")
            .msg(
                "synth.place.fp: no floorplan centroid candidate (a candidate needs more than {} macros, {} sibling copies and "
                "more "
                "than {:.0f} equivalent cells per copy): the stage runs as a plain placement; lower synth.place.fp.minimum, "
                "fp.min_macros or fp.min_copies to plan this design",
                v.centroid_min_macros, v.centroid_min_copies, v.centroid_minimum)
            .emit();
      }
      if (v.color_centroids && !v.placement_colors) {
        add_color_centroids(d, v.color_minimum);
      }
    }
    if (v.placement_colors) {
      v.fp_coloring = analyze_floorplan_colors(v, tech, v.frozen_centroids ? std::vector<int>{} : centroid_node_scopes(d, paths));
      d.node_centroid_color = v.fp_coloring.owner;
      d.centroid_color_names.clear();
      for (const auto& c : v.fp_coloring.colors) {
        d.centroid_color_names.push_back(c.name);
      }
      placement_color_centroids(d, paths, v.fp_coloring, v.color_minimum, v.frozen_centroids.has_value());
      v.hierarchy_centroids
          = std::count_if(d.centroid_groups.begin(), d.centroid_groups.end(), [](const auto& g) { return !g.name.starts_with("@placement:"); });
    }
  }
  if (v.native_orientations) {
    // Net-driver enumeration changes after standard-cell ECOs. A macro-frame
    // fingerprint describes pin geometry, so give that geometry a stable order.
    for (size_t i = 0; i < v.cells.size(); ++i) {
      if (!tech.macros.at(v.cells[i].macro).klass.starts_with("CORE")) {
        std::sort(d.flat_node2pin.begin() + d.flat_node2pin_start[i], d.flat_node2pin.begin() + d.flat_node2pin_start[i + 1],
                  [&](auto a, auto b) { return std::pair{d.pin_offset_x[a], d.pin_offset_y[a]} < std::pair{d.pin_offset_x[b], d.pin_offset_y[b]}; });
      }
    }
  }
  fence_chunk_origins(v, false);
  d.validate();
}
}  // namespace place_impl
namespace {
void append_previous_boundary(std::vector<int>& previous, const View& current, const View& baseline) {
  if (current.terminal_begin - current.cells.size() != baseline.terminal_begin - baseline.cells.size()
      || current.fp.terminals.size() != baseline.fp.terminals.size()) {
    throw std::runtime_error("GP replacement changed fixed placement exclusions or IO boundary");
  }
  for (size_t i = current.cells.size(); i < current.terminal_begin; ++i) {
    const auto old = baseline.cells.size() + i - current.cells.size();
    const auto& a = current.design;
    const auto& b = baseline.design;
    if (a.node_x[i] != b.node_x[old] || a.node_y[i] != b.node_y[old] || a.node_size_x[i] != b.node_size_x[old] || a.node_size_y[i] != b.node_size_y[old]
        || a.placement_mask(i) != b.placement_mask(old)) {
      throw std::runtime_error("GP replacement changed fixed placement exclusion geometry");
    }
    previous.push_back(old);
  }
  for (size_t i = 0; i < current.fp.terminals.size(); ++i) {
    previous.push_back(baseline.terminal_begin + i);
  }
}
// Rebuild a topology trial at the current overlapping GP coordinates. Stable
// names carry all surviving positions; inserted buffers have Steiner seeds.
void refresh_floorplan_view(View& v, const View& baseline, Result& state, const ph::Technology& tech, bool unknown_zero, bool logical_constants) {
  v = baseline;
  std::map<std::string, Cell> previous;
  for (const auto& cell : baseline.cells) {
    previous.emplace(cell.name, cell);
  }
  v.cells.clear();
  v.nets.clear();
  v.logical_ties.clear();
  v.cohesion_owners.clear();
  std::map<uint64_t, std::string> memories;
  for (auto node : state.graph->body().nodes()) {
    const std::string name(node.get_name());
    const auto old = previous.find(name);
    const auto io = node.get_subnode_io();
    if (old == previous.end() && !io) {
      continue;
    }
    const auto master = io ? std::string(io->get_name()) : old->second.macro.str();
    if (!tech.macros.contains(master)) {
      throw std::runtime_error("FP repair inserted an unmapped cell: " + name);
    }
    const auto& geometry = tech.macros.at(master);
    Cell cell;
    if (old != previous.end()) {
      cell = old->second;
    } else {
      if (!geometry.klass.starts_with("CORE")) {
        throw std::runtime_error("FP repair inserted a macro");
      }
      const auto seed = node.attr(attrs::place);
      if (!seed.has()) {
        throw std::runtime_error("FP repair buffer has no placement seed");
      }
      cell.place = seed.get();
      cell.name = name;
      auto origin = name;
      std::set<std::string> visited;
      while (!previous.contains(origin) && state.fp_buffer_origins.contains(origin) && visited.insert(origin).second) {
        origin = state.fp_buffer_origins.at(origin);
      }
      if (auto it = v.frozen_placement_owner.find(origin); it != v.frozen_placement_owner.end()) {
        v.frozen_placement_owner[name] = it->second;
      }
      for (auto& members : v.frozen_members) {
        if (std::find(members.begin(), members.end(), origin) != members.end()) {
          members.push_back(name);
        }
      }
      if (gu::Placement_block::has(node)) {
        cell.block = gu::Placement_block::text(node);
      }
    }
    if (old != previous.end() && !tech.macros.at(old->second.macro).klass.starts_with("CORE") && master != old->second.macro) {
      throw std::runtime_error("FP repair changed a macro master");
    }
    cell.node = node;
    cell.macro = master;
    cell.place.width = std::llround(geometry.width * tech.dbu);
    cell.place.height = std::llround(geometry.height * tech.dbu);
    if (cell.place.width > v.design.layout.xh - v.design.layout.xl || cell.place.height > v.design.layout.yh - v.design.layout.yl) {
      throw std::runtime_error("FP repair cell does not fit the current core: " + name);
    }
    if (cell.place.status != Status::FIXED && cell.place.status != Status::LOCKED && !cell.locked) {
      cell.place.x = std::clamp(cell.place.x, int64_t(v.design.layout.xl), int64_t(v.design.layout.xh) - cell.place.width);
      cell.place.y = std::clamp(cell.place.y, int64_t(v.design.layout.yl), int64_t(v.design.layout.yh) - cell.place.height);
    }
    if (!io) {
      memories.emplace(node.get_debug_nid(), master);
    }
    if (gu::Color_group::has(node)) {
      v.cohesion_owners.emplace(name, gu::Color_group::text(node));
    }
    v.cells.push_back(std::move(cell));
  }
  Resolver resolve(tech, memories, unknown_zero);
  collect_control_roles(*state.graph, resolve, v.prects);
  state.prects = v.prects;
  const auto connect = [&](Pin p, int bit, Endpoint sink) {
    const auto driver = resolve.bit(p, bit);
    if (driver.constant < 0) {
      v.nets[driver].push_back(std::move(sink));
    } else if (logical_constants) {
      v.logical_ties.emplace(std::move(sink), driver.constant);
    } else {
      throw std::runtime_error("FP repair introduced an unmaterialized constant driver");
    }
  };
  for (const auto& decl : state.graph->get_io()->get_output_pin_decls()) {
    const auto drivers = state.graph->get_output_pin(decl.name).get_driver_pins();
    if (drivers.size() != 1) {
      throw std::runtime_error("FP repair changed top output drivers");
    }
    for (int b = 0; b < std::max(1, int(decl.bits)); ++b) {
      connect(drivers.front(), b, {"PIN", bit_name(decl.name, std::max(1, int(decl.bits)), b), -1});
    }
  }
  for (const auto& cell : v.cells) {
    const bool memory = memories.contains(cell.node.get_debug_nid());
    for (auto sink : cell.node.inp_sorted_pins()) {
      if (memory && !state_proxy_input(cell.node, sink.get_port_id())) {
        continue;
      }
      const auto drivers = sink.get_driver_pins();
      if (drivers.size() != 1) {
        throw std::runtime_error("FP repair input needs one driver: " + cell.name);
      }
      if (memory) {
        for (int b = 0; b < std::max(1, gu::bits_of(drivers.front())); ++b) {
          connect(drivers.front(), b, {cell.name, memory_pin(sink.get_port_id(), b, false), -1});
        }
      } else {
        const auto pin = pin_name(sink);
        const auto& pins = tech.macros.at(cell.macro).pins;
        if (pins.contains(pin)) {
          connect(drivers.front(), 0, {cell.name, pin, -1});
        } else {
          unsigned count = 0;
          for (int b = 0; pins.contains(std::format("{}[{}]", pin, b)); ++b, ++count) {
            connect(drivers.front(), b, {cell.name, std::format("{}[{}]", pin, b), -1});
          }
          if (!count) {
            throw std::runtime_error("FP repair input absent from LEF: " + cell.name + ":" + pin);
          }
        }
      }
    }
  }
  make_arrays(v, tech);
  snapshot_frame(state.floorplan, v);
  for (const auto& c : v.cells) {
    c.node.attr(attrs::place).set(c.place);
  }
}
// Routing-track correction belongs between macro legalization and row packing.
// Macro tile snap (with legroute): a movable macro's halo
// frame starts on a corner of the legroute tile grid (2 x the widest flop, two rows) so the tiles around it stay
// whole; the track alignment that follows moves it by less than a pitch. Fixed macros keep their custom location,
// and a snap that leaves the rows or overlaps another macro's halo frame is skipped.
static void snap_macros_to_tiles(const View& v, const ph::Technology& tech, std::vector<ph::Component>& frame) {
  if (v.fp.rows.empty()) {
    return;
  }
  int64_t flop = 0;
  for (const auto& c : v.cells) {
    const auto& m = tech.macros.at(c.macro);
    if (m.klass.starts_with("CORE") && std::any_of(m.pins.begin(), m.pins.end(), [](const auto& p) { return p.second.use == "CLOCK"; })) {
      flop = std::max<int64_t>(flop, std::llround(m.width * v.fp.dbu));
    }
  }
  const auto site = tech.sites.find(v.fp.rows.front().site);
  if (flop <= 0 || site == tech.sites.end()) {
    return;
  }
  Legroute_tile tile;
  const auto step = std::llround(site->second.width * v.fp.dbu);
  tile.w = (2 * flop + step - 1) / step * step;
  tile.h = 2 * std::llround(site->second.height * v.fp.dbu);
  tile.x0 = tile.y0 = std::numeric_limits<int64_t>::max();
  int64_t xh = std::numeric_limits<int64_t>::min(), yh = xh;
  for (const auto& r : v.fp.rows) {
    tile.x0 = std::min(tile.x0, r.x);
    tile.y0 = std::min(tile.y0, r.y);
    xh = std::max(xh, r.x + r.count * r.step);
    yh = std::max(yh, r.y + tile.h / 2);
  }
  const auto frame_of = [&](const ph::Component& c) {
    return ph::Rect{double(c.place.x - v.halo_x), double(c.place.y - v.halo_y), double(c.place.x + c.place.width + v.halo_x),
                    double(c.place.y + c.place.height + v.halo_y)};
  };
  for (auto& c : frame) {
    if (c.place.status != Status::PLACED || tech.macros.at(c.macro).klass.starts_with("CORE")) {
      continue;
    }
    const auto [x, y] = snap_to_tiles(tile, c.place.x, c.place.y, v.halo_x, v.halo_y);
    auto moved = c;
    moved.place.x = x;
    moved.place.y = y;
    const auto f = frame_of(moved);
    bool ok = f.xl >= tile.x0 - v.halo_x && f.yl >= tile.y0 - v.halo_y && f.xh <= xh + v.halo_x && f.yh <= yh + v.halo_y;
    for (const auto& o : frame) {
      if (!ok) {
        break;
      }
      if (&o != &c && !tech.macros.at(o.macro).klass.starts_with("CORE")) {
        // Two macro bodies keep max(channel, both halos); snapping never re-creates touching macros.
        const auto sx = std::max(v.channel_x, 2 * v.halo_x), sy = std::max(v.channel_y, 2 * v.halo_y);
        const auto &a = moved.place, &b = o.place;
        ok = a.x + a.width + sx <= b.x || b.x + b.width + sx <= a.x || a.y + a.height + sy <= b.y || b.y + b.height + sy <= a.y;
      }
    }
    if (ok) {
      c.place.x = x;
      c.place.y = y;
    }
  }
}
// macro.edge_snap after native macro legalization: movable, ungrouped hard
// macros slide toward their nearest core edge across slivers of at most
// v.edge_snap_x/y. Fixed macros and fixed non-CORE/non-soft geometry are
// obstacles; movable cells and soft blocks are not (cells are legalized later).
// Track alignment runs afterwards and keeps every clearance.
void snap_macros_to_core_edges(View& v, const ph::Technology& tech, dp::Design& physical) {
  const auto& l = physical.layout;
  if (v.edge_snap_x < 0 || v.edge_snap_y < 0) {
    // auto: one tenth of the core extent per axis (the notch threshold of OpenROAD's mpl), where the cells need so much of the core that
    // they also fill the strips behind the macros. With room elsewhere they stay out of them, and the move would only make the wires of the
    // macros longer.
    double cells = 0, room = (l.xh - l.xl) * (l.yh - l.yl);
    for (size_t i = 0; i < physical.node_x.size(); ++i) {
      if ((i < v.cells.size() && ph::soft_block(tech.macros.at(v.cells[i].macro))) || physical.placement_mask(i) == dp::PlacementMask::soft) {
        continue;
      }
      const double area = double(physical.node_size_x[i]) * double(physical.node_size_y[i]);
      if (physical.node_macro[i] || physical.legalization_fixed(i)) {
        room -= area;
      } else {
        cells += area;
      }
    }
    const double reach = cells >= .2 * room ? .1 : 0;
    if (v.edge_snap_x < 0) {
      v.edge_snap_x = std::llround(reach * (l.xh - l.xl));
    }
    if (v.edge_snap_y < 0) {
      v.edge_snap_y = std::llround(reach * (l.yh - l.yl));
    }
  }
  if ((v.edge_snap_x <= 0 && v.edge_snap_y <= 0 && !v.sliver_snap) || physical.node_macro.empty()) {
    return;
  }
  std::vector<Edge_object> objects;
  std::vector<size_t> indexes;
  // per master and orientation: the faces with signal pins and the routing-track lattice of the origin
  struct Face_lattice {
    unsigned faces = 0;
    std::optional<Macro_track_lattice> lattice;
  };
  std::map<std::pair<std::string, int>, Face_lattice> masters;
  const auto face_lattice = [&](const std::string& master, ph::Orientation orientation) -> const Face_lattice& {
    auto [it, fresh] = masters.try_emplace({master, int(orientation)});
    if (!fresh) {
      return it->second;
    }
    const auto& m = tech.macros.at(master);
    const auto w = ph::swaps_axes(orientation) ? m.height : m.width;
    const auto h = ph::swaps_axes(orientation) ? m.width : m.height;
    for (const auto& [name, pin] : m.pins) {
      if (pin.use == "POWER" || pin.use == "GROUND") {
        continue;
      }
      for (const auto& shape : pin.shapes) {
        const auto r = ph::orient_rect(shape.rect.translated(m.origin_x, m.origin_y), m.width, m.height, orientation);
        // a pin within a micron of a face serves that face
        it->second.faces |= (r.xl <= 1 ? 1u : 0u) | (w - r.xh <= 1 ? 2u : 0u) | (r.yl <= 1 ? 4u : 0u) | (h - r.yh <= 1 ? 8u : 0u);
      }
    }
    it->second.lattice = macro_track_lattice(tech, v.fp, master, orientation);
    return it->second;
  };
  for (size_t i = 0; i < physical.node_x.size(); ++i) {
    const bool cell = i < v.cells.size();
    if ((cell && ph::soft_block(tech.macros.at(v.cells[i].macro))) || physical.placement_mask(i) == dp::PlacementMask::soft) {
      continue;
    }
    const bool macro = physical.node_macro[i] && physical.placement_mask(i) == dp::PlacementMask::none;
    const bool movable = !physical.legalization_fixed(i);
    if (!macro && movable) {
      continue;  // movable standard cells are legalized after the macros
    }
    const auto w = std::llround(physical.node_size_x[i]), h = std::llround(physical.node_size_y[i]);
    if (w <= 0 || h <= 0) {
      continue;
    }
    const auto x = std::llround(physical.node_x[i]), y = std::llround(physical.node_y[i]);
    const bool grouped = !physical.node_group_id.empty() && physical.node_group_id[i] != 0;
    Edge_object object{x, y, x + w, y + h, macro && movable && !grouped, macro};
    if (macro && cell) {
      const auto orientation = physical.node_orientation.empty() ? ph::Orientation::N : physical_orientation(physical.node_orientation[i]);
      const auto& fl = face_lattice(v.cells[i].macro, orientation);
      object.pin_faces = fl.faces;
      if (fl.lattice) {
        for (int axis = 0; axis < 2; ++axis) {
          object.period[axis] = fl.lattice->period[axis];
          object.phases[axis] = fl.lattice->phases[axis];
        }
      }
    }
    objects.push_back(std::move(object));
    indexes.push_back(i);
  }
  Edge_snap_limits limits;
  limits.core_xl = std::llround(l.xl);
  limits.core_yl = std::llround(l.yl);
  limits.core_xh = std::llround(l.xh);
  limits.core_yh = std::llround(l.yh);
  // The native legality check keeps each movable macro's planning pad inside the core and apart.
  limits.halo_x = std::max(v.halo_x, v.plan_pad_x);
  limits.halo_y = std::max(v.halo_y, v.plan_pad_y);
  limits.space_x = std::max(v.channel_x, 2 * limits.halo_x);
  limits.space_y = std::max(v.channel_y, 2 * limits.halo_y);
  limits.max_gap_x = std::max<int64_t>(0, v.edge_snap_x);
  limits.max_gap_y = std::max<int64_t>(0, v.edge_snap_y);
  limits.slivers = v.sliver_snap;
  limits.grid = channel_grid(tech);
  limits.pin_edge_x = v.pin_edge_x;
  limits.pin_edge_y = v.pin_edge_y;
  const auto report = snap_macros_to_edges(objects, limits);
  for (size_t j = 0; j < objects.size(); ++j) {
    physical.node_x[indexes[j]] = objects[j].xl;
    physical.node_y[indexes[j]] = objects[j].yl;
  }
  v.edge_snap_moved += report.moved;
  v.edge_snap_moves += report.moves;
  v.edge_snap_distance += report.distance;
}
// macro.dead_space: the obstacles of the dead-space raster and the collapse
// pass. Soft blocks and movable standard cells are not obstacles (as in the
// edge snap); hard macros are, movable or fixed, and so is fixed geometry.
std::vector<Dead_space_object> dead_space_objects(const View& v, const ph::Technology& tech, const dp::Design& physical, std::vector<size_t>& indexes) {
  std::vector<Dead_space_object> objects;
  indexes.clear();
  for (size_t i = 0; i < physical.node_x.size(); ++i) {
    const bool cell = i < v.cells.size();
    if ((cell && ph::soft_block(tech.macros.at(v.cells[i].macro))) || physical.placement_mask(i) == dp::PlacementMask::soft) {
      continue;
    }
    const bool macro = physical.node_macro[i] && physical.placement_mask(i) == dp::PlacementMask::none;
    const bool movable = !physical.legalization_fixed(i);
    if (!macro && movable) {
      continue;
    }
    const auto w = std::llround(physical.node_size_x[i]), h = std::llround(physical.node_size_y[i]);
    if (w <= 0 || h <= 0) {
      continue;
    }
    const auto x = std::llround(physical.node_x[i]), y = std::llround(physical.node_y[i]);
    const auto group = physical.node_group_id.empty() ? uint64_t{0} : physical.node_group_id[i];
    objects.push_back({x, y, x + w, y + h, macro && movable, macro, group});
    indexes.push_back(i);
  }
  return objects;
}
}  // namespace
namespace place_impl {
// Technology-derived thresholds: a raster pitch of whole rows (at most
// max_cells_axis cells per axis), the macro channel, the notch width (one
// tenth of the core extent per axis unless given) and the island area
// (island_cells average movable standard cells; one row height squared each
// when the design has none).
Dead_space_limits dead_space_limits(const View& v, const ph::Technology& tech, const dp::Design& physical, const Dead_space_options& o) {
  const auto& l = physical.layout;
  Dead_space_limits d;
  d.core_xl = std::llround(l.xl);
  d.core_yl = std::llround(l.yl);
  d.core_xh = std::llround(l.xh);
  d.core_yh = std::llround(l.yh);
  const auto row = std::max<int64_t>(1, std::llround(l.row_height));
  const auto extent = std::max(d.core_xh - d.core_xl, d.core_yh - d.core_yl);
  const auto rows = std::max<int64_t>(1, (extent + row * o.max_cells_axis - 1) / (row * o.max_cells_axis));
  d.pitch = rows * row;
  d.channel_x = v.channel_x;
  d.channel_y = v.channel_y;
  d.narrow_x = o.narrow_um < 0 ? (d.core_xh - d.core_xl) / 10 : std::llround(o.narrow_um * tech.dbu);
  d.narrow_y = o.narrow_um < 0 ? (d.core_yh - d.core_yl) / 10 : std::llround(o.narrow_um * tech.dbu);
  d.pocket_fraction = o.pocket_fraction;
  double area = 0;
  int64_t cells = 0;
  for (int i = 0; i < physical.num_movable && i < static_cast<int>(physical.node_x.size()); ++i) {
    const bool soft = (static_cast<size_t>(i) < v.cells.size() && ph::soft_block(tech.macros.at(v.cells[i].macro)))
                      || physical.placement_mask(i) == dp::PlacementMask::soft;
    if (!physical.node_macro[i] && !soft && physical.node_size_x[i] > 0 && physical.node_size_y[i] > 0) {
      area += physical.node_size_x[i] * physical.node_size_y[i];
      ++cells;
    }
  }
  const double average = cells ? area / double(cells) : double(row) * double(row);
  d.min_area = std::llround(o.island_cells * average);
  return d;
}
}  // namespace place_impl
namespace {
// QoR `macro_dead_space`: the metric of the current macro frame, its
// thresholds, the largest components with raster outlines, and the collapse.
rapidjson::Value dead_space_json(const View& v, const ph::Technology& tech, const dp::Design& physical, const Dead_space_options& o,
                                 rapidjson::Document::AllocatorType& allocator) {
  std::vector<size_t> indexes;
  const auto objects = dead_space_objects(v, tech, physical, indexes);
  const auto limits = dead_space_limits(v, tech, physical, o);
  std::vector<Dead_space_rect> obstacles;
  for (const auto& b : objects) {
    const auto hx = b.macro ? v.halo_x : 0, hy = b.macro ? v.halo_y : 0;
    obstacles.push_back({b.xl - hx, b.yl - hy, b.xh + hx, b.yh + hy});
  }
  const auto report = measure_dead_space(obstacles, limits, true);
  const auto um = [&](int64_t d) { return double(d) / tech.dbu; };
  const auto um2 = [&](int64_t a) { return double(a) / tech.dbu / tech.dbu; };
  const auto box = [&](const Dead_space_rect& r) {
    rapidjson::Value a(rapidjson::kArrayType);
    for (const auto c : {r.xl, r.yl, r.xh, r.yh}) {
      a.PushBack(um(c), allocator);
    }
    return a;
  };
  const auto kind = [](Dead_kind k) { return k == Dead_kind::notch ? "notch" : k == Dead_kind::pocket ? "pocket" : "island"; };
  const auto pair = [&](int64_t x, int64_t y) {
    rapidjson::Value a(rapidjson::kArrayType);
    a.PushBack(um(x), allocator);
    a.PushBack(um(y), allocator);
    return a;
  };
  rapidjson::Value out(rapidjson::kObjectType);
  out.AddMember("collapse", o.collapse, allocator);
  out.AddMember("pitch_um", um(report.pitch), allocator);
  rapidjson::Value grid(rapidjson::kArrayType);
  grid.PushBack(report.grid_x, allocator);
  grid.PushBack(report.grid_y, allocator);
  out.AddMember("grid", grid, allocator);
  out.AddMember("channel_um", pair(limits.channel_x, limits.channel_y), allocator);
  out.AddMember("narrow_um", pair(limits.narrow_x, limits.narrow_y), allocator);
  out.AddMember("pocket_fraction", limits.pocket_fraction, allocator);
  out.AddMember("island_cells", o.island_cells, allocator);
  out.AddMember("island_area_um2", um2(limits.min_area), allocator);
  out.AddMember("free_um2", um2(report.free_area), allocator);
  out.AddMember("dead_um2", um2(report.dead_area), allocator);
  out.AddMember("dead_pct", report.free_area ? 100.0 * double(report.dead_area) / double(report.free_area) : 0.0, allocator);
  out.AddMember("notch_um2", um2(report.notch_area), allocator);
  out.AddMember("pocket_um2", um2(report.pocket_area), allocator);
  out.AddMember("island_um2", um2(report.island_area), allocator);
  out.AddMember("stranded_um2", um2(report.stranded_area), allocator);
  out.AddMember("count", static_cast<uint64_t>(report.components.size()), allocator);
  rapidjson::Value components(rapidjson::kArrayType);
  size_t rects = 0;
  for (size_t k = 0; k < report.components.size() && k < 64; ++k) {
    const auto& c = report.components[k];
    rapidjson::Value j(rapidjson::kObjectType);
    j.AddMember("area_um2", um2(c.area), allocator);
    j.AddMember("kind", rapidjson::StringRef(kind(c.kind)), allocator);
    j.AddMember("bbox_um", box(c.bbox), allocator);
    rapidjson::Value outline(rapidjson::kArrayType);
    for (const auto& r : c.rects) {
      if (rects++ >= 4096) {
        break;
      }
      outline.PushBack(box(r), allocator);
    }
    j.AddMember("rects_um", outline, allocator);
    if (k == 0) {
      rapidjson::Value largest(rapidjson::kObjectType);
      largest.AddMember("area_um2", um2(c.area), allocator);
      largest.AddMember("kind", rapidjson::StringRef(kind(c.kind)), allocator);
      largest.AddMember("bbox_um", box(c.bbox), allocator);
      out.AddMember("largest", largest, allocator);
    }
    components.PushBack(j, allocator);
  }
  out.AddMember("components", components, allocator);
  if (v.dead_space_collapse) {
    const auto& r = *v.dead_space_collapse;
    rapidjson::Value c(rapidjson::kObjectType);
    c.AddMember("before_dead_um2", um2(r.before.dead_area), allocator);
    c.AddMember("after_dead_um2", um2(r.after.dead_area), allocator);
    c.AddMember("before_stranded_um2", um2(r.before.stranded_area), allocator);
    c.AddMember("after_stranded_um2", um2(r.after.stranded_area), allocator);
    c.AddMember("moves", r.moves, allocator);
    c.AddMember("moved_macros", r.moved, allocator);
    c.AddMember("distance_um", um(r.distance), allocator);
    c.AddMember("hpwl_delta_um", r.wl_delta / tech.dbu, allocator);
    c.AddMember("candidates", r.candidates, allocator);
    out.AddMember("collapse_report", c, allocator);
  }
  return out;
}
// macro.dead_space collapse after the edge snap: translate movable hard macros
// (or their aligned column/row or block slice) into dead regions. Legality
// uses the same planning pad and spacing as the edge snap; the wirelength
// estimate is the HPWL of the moved macros' nets at the current (global)
// cell positions, bounded per move and in total as fractions of the initial
// HPWL of all nets touching a movable macro.
void collapse_macro_dead_space(View& v, const ph::Technology& tech, dp::Design& physical, const Dead_space_options& o, int threads) {
  if (physical.node_macro.empty() || o.max_moves <= 0) {
    return;
  }
  std::vector<size_t> indexes;
  auto objects = dead_space_objects(v, tech, physical, indexes);
  if (std::none_of(objects.begin(), objects.end(), [](const auto& b) { return b.movable; })) {
    return;
  }
  Dead_space_collapse_limits limits;
  limits.metric = dead_space_limits(v, tech, physical, o);
  limits.metric_halo_x = v.halo_x;
  limits.metric_halo_y = v.halo_y;
  limits.halo_x = std::max(v.halo_x, v.plan_pad_x);
  limits.halo_y = std::max(v.halo_y, v.plan_pad_y);
  limits.space_x = std::max(v.channel_x, 2 * limits.halo_x);
  limits.space_y = std::max(v.channel_y, 2 * limits.halo_y);
  limits.grid = channel_grid(tech);
  limits.max_moves = o.max_moves;
  limits.threads = std::max(1, threads);
  limits.min_gain = 4 * limits.metric.pitch * limits.metric.pitch;
  double initial = 0;
  const auto cost = dead_space_hpwl_cost(physical, indexes, objects, &initial);
  limits.wl_move_budget = o.hpwl_move * initial;
  limits.wl_total_budget = o.hpwl_total * initial;
  auto report = collapse_dead_space(objects, limits, cost);
  for (size_t j = 0; j < objects.size(); ++j) {
    physical.node_x[indexes[j]] = objects[j].xl;
    physical.node_y[indexes[j]] = objects[j].yl;
  }
  if (!v.dead_space_collapse) {
    v.dead_space_collapse = std::move(report);
    return;
  }
  auto& total = *v.dead_space_collapse;
  total.after = std::move(report.after);
  total.moves += report.moves;
  total.moved += report.moved;
  total.distance += report.distance;
  total.wl_delta += report.wl_delta;
  total.candidates += report.candidates;
}
// Represent the complement as hard placement blockages. A stepped chunk
// can have several touching rectangles, so leave their shared edges open.
static std::vector<ph::Rect> outside_chunk(ph::Rect die, Chunk_regions regions) {
  std::vector<ph::Rect> outside{die};
  for (const auto& [xl, yl, xh, yh] : regions) {
    std::vector<ph::Rect> next;
    for (const auto& r : outside) {
      const auto a = r.intersection({xl, yl, xh, yh});
      if (a.empty()) {
        next.push_back(r);
        continue;
      }
      for (const ph::Rect piece : {
               ph::Rect{r.xl, r.yl, a.xl, r.yh},
               {a.xh, r.yl, r.xh, r.yh},
               {a.xl, r.yl, a.xh, a.yl},
               {a.xl, a.yh, a.xh, r.yh}
      }) {
        if (!piece.empty()) {
          next.push_back(piece);
        }
      }
    }
    outside = std::move(next);
  }
  return outside;
}

// Repair pin access in each home with fixed obstacles and completed groups.
static bool align_chunk_macros(const View& v, const ph::Technology& tech, std::vector<ph::Component>& frame, const std::vector<size_t>& indexes,
                               const std::vector<uint64_t>& rigid_ids, int64_t hx, int64_t hy, const Pg_macro_alignment* pdn, bool& aligned) {
  const auto& homes = *v.chunk_homes;
  const auto owner = chunk_membership(v, homes);
  std::map<std::string_view, std::vector<size_t>> groups;
  std::map<uint64_t, std::string_view> rigid_home;
  std::vector<ph::Component> placed;
  for (size_t i = 0; i < frame.size(); ++i) {
    if (frame[i].place.status != Status::PLACED) {
      placed.push_back(frame[i]);
      continue;
    }
    const auto home = owner[indexes[i]];
    if (home.empty()) {
      throw std::runtime_error("no chunk assigned to macro " + frame[i].name);
    }
    if (rigid_ids[i] && rigid_home.try_emplace(rigid_ids[i], home).first->second != home) {
      throw std::runtime_error("rigid macro group spans different chunks at " + frame[i].name);
    }
    groups[home].push_back(i);
  }
  if (groups.empty()) {
    return false;
  }
  ph::Floorplan layout;
  layout.dbu = v.fp.dbu;
  layout.die = v.fp.die;
  layout.rows = v.fp.rows;
  layout.tracks = v.fp.tracks;
  layout.terminals = v.fp.terminals;
  layout.blockages = v.fp.blockages;
  auto& outside = layout.blockages.emplace_back().rectangles;
  aligned = true;
  for (const auto& [home, members] : groups) {
    const auto& regions = homes.regions.at(std::string(home));
    outside = outside_chunk(layout.die, regions);
    // A placement blockage excludes the body. Expand the complement so
    // a pin-access adjustment keeps the entire planning halo in the home.
    for (auto& rect : outside) {
      rect.xl -= hx;
      rect.xh += hx;
      rect.yl -= hy;
      rect.yh += hy;
    }
    const size_t first = placed.size();
    std::vector<uint64_t> ids(first);
    bool rigid = false;
    for (auto i : members) {
      ids.push_back(rigid_ids[i]);
      rigid |= rigid_ids[i] != 0;
      placed.push_back(frame[i]);
    }
    bool on_grid = false;
    try {
      if (rigid) {
        legalize_rigid_macro_tracks(tech, layout, placed, ids, hx, hy, true, v.channel_x, v.channel_y, pdn, &on_grid, &v.off_track_macros);
      } else {
        legalize_macro_tracks(tech, layout, placed, hx, hy, true, v.channel_x, v.channel_y, pdn, &on_grid, true, &v.off_track_macros);
      }
    } catch (const Macro_placement_no_space& error) {
      // More area on the die does not relax a fixed chunk boundary.
      throw Chunk_placement_error(home, error.what());
    }
    aligned &= on_grid;
    for (size_t j = 0; j < members.size(); ++j) {
      auto& p = placed[first + j].place;
      frame[members[j]].place = p;
      p.status = Status::FIXED;
    }
  }
  return true;
}
// Movable CORE coordinates are not obstacles until the native cell legalizer
// packs them; explicit fixed cells and all macro hard halos remain obstacles.
bool align_macro_geometry(const View& v, const ph::Technology& tech, dp::Design& physical, bool move, bool freeze_all, bool tile_snap = false) {
  if (std::none_of(physical.node_macro.begin(), physical.node_macro.begin() + v.cells.size(), [](auto macro) { return macro; })) {
    return false;
  }
  std::vector<ph::Component> frame;
  std::vector<size_t> indexes;
  std::vector<uint64_t> rigid_ids;
  for (size_t i = 0; i < v.cells.size(); ++i) {
    if (physical.placement_mask(i) == dp::PlacementMask::soft || ph::soft_block(tech.macros.at(v.cells[i].macro))) {
      continue;  // soft blocks are neither track-aligned nor obstacles
    }
    const bool macro = physical.node_macro[i];
    if (!macro && !physical.legalization_fixed(i)) {
      continue;
    }
    const auto& c = v.cells[i];
    auto place = c.place;
    place.x = std::llround(physical.node_x[i]);
    place.y = std::llround(physical.node_y[i]);
    place.width = std::llround(physical.node_size_x[i]);
    place.height = std::llround(physical.node_size_y[i]);
    if (!physical.node_orientation.empty()) {
      place.orientation = physical_orientation(physical.node_orientation[i]);
    }
    place.status = physical.legalization_fixed(i) || (macro && freeze_all) ? Status::FIXED : Status::PLACED;
    frame.push_back({c.name, c.macro, place});
    indexes.push_back(i);
    rigid_ids.push_back(physical.node_group_id.empty() ? 0 : physical.node_group_id[i]);
  }
  if (move && tile_snap && !v.partitioned()) {
    snap_macros_to_tiles(v, tech, frame);
  }
  // Moving macros are still being planned: keep their native planning pad (halo or half the channel).
  const auto hx = move ? std::max(v.halo_x, v.plan_pad_x) : v.halo_x;
  const auto hy = move ? std::max(v.halo_y, v.plan_pad_y) : v.halo_y;
  const auto pdn = move ? macro_pdn_alignment(v, tech) : std::nullopt;
  bool aligned = false;
  if (!move || !v.partitioned() || !align_chunk_macros(v, tech, frame, indexes, rigid_ids, hx, hy, pdn ? &*pdn : nullptr, aligned)) {
    if (std::any_of(rigid_ids.begin(), rigid_ids.end(), [](auto id) { return id != 0; })) {
      legalize_rigid_macro_tracks(tech, v.fp, frame, rigid_ids, hx, hy, move, v.channel_x, v.channel_y, pdn ? &*pdn : nullptr, &aligned, &v.off_track_macros);
    } else {
      legalize_macro_tracks(tech, v.fp, frame, hx, hy, move, v.channel_x, v.channel_y, pdn ? &*pdn : nullptr, &aligned, true, &v.off_track_macros);
    }
  }
  if (pdn) {
    ++v.pdn_alignments;
    v.pdn_fallbacks += !aligned;
  }
  bool changed = false;
  if (move) {
    for (size_t j = 0; j < frame.size(); ++j) {
      const auto i = indexes[j];
      if (!physical.node_macro[i]) {
        continue;
      }
      changed |= physical.node_x[i] != frame[j].place.x || physical.node_y[i] != frame[j].place.y;
      physical.node_x[i] = frame[j].place.x;
      physical.node_y[i] = frame[j].place.y;
    }
  }
  return changed;
}
// Native row/overlap legality. Soft blocks (LEF CLASS BLOCK SOFT) keep their
// GP pose and may overlap anything, so they are checked as zero-size nodes.
bool native_legal(const View& v, const ph::Technology& tech, const dp::Design& physical) {
  std::vector<size_t> soft;
  for (size_t i = 0; i < v.cells.size() && i < physical.node_x.size(); ++i) {
    if (ph::soft_block(tech.macros.at(v.cells[i].macro))) {
      soft.push_back(i);
    }
  }
  if (soft.empty()) {
    return dp::is_legal(physical);
  }
  // Check the geometry without the soft blocks (and without nets, which legality does not read).
  dp::Design rest;
  rest.layout = physical.layout;
  size_t next = 0;
  const auto copy = [&](const auto& from, auto& to, size_t i) {
    if (!from.empty()) {
      to.push_back(from[i]);
    }
  };
  for (size_t i = 0; i < physical.node_x.size(); ++i) {
    if (next < soft.size() && soft[next] == i) {
      ++next;
      continue;
    }
    rest.node_x.push_back(physical.node_x[i]);
    rest.node_y.push_back(physical.node_y[i]);
    rest.node_size_x.push_back(physical.node_size_x[i]);
    rest.node_size_y.push_back(physical.node_size_y[i]);
    copy(physical.node_macro, rest.node_macro, i);
    copy(physical.node_placement_mask, rest.node_placement_mask, i);
    copy(physical.node_halo_x, rest.node_halo_x, i);
    copy(physical.node_halo_y, rest.node_halo_y, i);
    copy(physical.node_orientation, rest.node_orientation, i);
    rest.num_movable += i < static_cast<size_t>(physical.num_movable);
  }
  rest.build_maps();
  return dp::is_legal(rest);
}
static bool inside_chunk(Chunk_regions home, const Ann_place& p) {
  return chunk_contains(home, {double(p.x), double(p.y), double(p.x + p.width), double(p.y + p.height)});
}

// Native detail, tie relocation and incremental edits can change a legal GP
// pose. Project wishes only. Real sites must be packed around obstacles again.
static bool enforce_cell_chunks(View& v, const ph::Technology& tech, bool provisional, bool legal) {
  const auto& homes = *v.chunk_homes;
  const auto owner = chunk_membership(v, homes);
  bool moved = false;
  for (size_t i = 0; i < v.cells.size(); ++i) {
    auto& c = v.cells[i];
    const bool fixed = v.design.node_macro[i] || v.design.legalization_fixed(i);
    if (owner[i].empty() || ((legal || provisional || fixed) && inside_chunk(homes.regions.at(std::string(owner[i])), c.place))) {
      continue;
    }
    if (fixed) {
      throw std::runtime_error(std::format("fixed cell or macro {} extends outside chunk {}", c.name.view(), owner[i]));
    }
    if (!provisional) {
      ph::Floorplan frame;
      frame.dbu = v.fp.dbu;
      frame.die = v.fp.die;
      frame.rows = v.fp.rows;
      frame.blockages = v.fp.blockages;
      frame.components.reserve(v.cells.size());
      for (const auto& cell : v.cells) {
        frame.components.push_back({cell.name, cell.macro, cell.place});
        if (cell.locked) {
          frame.components.back().place.status = Status::FIXED;
        }
      }
      const Occupancy_controls controls{
          .max_density = 1., .padding_sites = 0, .macro_halo_x_dbu = v.halo_x, .macro_halo_y_dbu = v.halo_y, .macro_halos = v.macro_halos};
      legalize_chunk_cells(tech, frame, chunk_regions(v, homes, frame), controls);
      for (size_t j = 0; j < v.cells.size(); ++j) {
        if (!v.cells[j].locked) {
          v.cells[j].place = frame.components[j].place;
        }
      }
      moved = true;
      break;
    }
    const auto box = chunk_fence_box(v, homes, i, owner[i]).value();
    c.place.x = std::clamp<int64_t>(c.place.x, std::ceil(box.xl), std::floor(box.xh));
    c.place.y = std::clamp<int64_t>(c.place.y, std::ceil(box.yl), std::floor(box.yh));
    moved = true;
  }
  if (moved) {
    make_arrays(v, tech);
  }
  return moved;
}
bool macro_tracks_valid(const View& v, const ph::Technology& tech, dp::Design& physical) {
  try {
    align_macro_geometry(v, tech, physical, false, true);
    return true;
  } catch (const std::runtime_error&) {
    return false;
  }
}
}  // namespace
namespace place_impl {
// Row flips apply only to CORE cells; BLOCK macros keep their supplied
// orientation. Shared by capture() and restore_cache() so cold and warm runs
// agree. Returns false when an FS row needs a master without SYMMETRY X.
bool apply_row_orientation(Ann_place& place, const ph::Macro& master, Orientation row) {
  if (!master.klass.starts_with("CORE")) {
    return true;
  }
  if (row == Orientation::FS && !master.symmetry_x) {
    return false;
  }
  place.orientation = row;
  return true;
}
bool apply_row_orientation(Cell& c, const ph::Technology& tech, Orientation row) { return apply_row_orientation(c.place, tech.macros.at(c.macro), row); }
}  // namespace place_impl
namespace {
// Nothing legalizes a wished position, so a solver result may lie beyond the first or last row (a buffer of a port at the die
// edge). The router owns the sites; here the cell only has to be on a row.
void wished_row(const View& v, Ann_place& place, double row_height) {
  if (!v.wished_rows || v.fp.rows.empty() || row_height <= 0) {
    return;
  }
  // Only a position outside the rows moves: every other wish stays where global placement put it.
  const int64_t y0 = v.fp.rows.front().y, y1 = v.fp.rows.back().y;
  const auto row = std::llround(double(place.y - y0) / row_height);
  if (row < 0) {
    place.y = y0;
  } else if (row >= static_cast<long long>(v.fp.rows.size())) {
    place.y = y1;
  }
}
}  // namespace
namespace place_impl {
Ann_place Geometry_view::pose(size_t index) const {
  const auto& cell = view.cells[index];
  auto result = cell.place;
  if (solver_positions) {
    result.x = std::llround(design.node_x[index]);
    result.y = std::llround(design.node_y[index]);
  }
  // The old legal snapshot installed rounded solver positions before capture's
  // fixed-cell check. Fixed/locked orientations and status remain authoritative.
  if (!legal_technology || cell.locked || result.status == Status::FIXED || result.status == Status::LOCKED) {
    return result;
  }
  const auto& master = legal_technology->macros.at(cell.macro);
  if (master.klass.starts_with("CORE")) {
    wished_row(view, result, design.layout.row_height);
    const auto row = static_cast<size_t>(std::llround((result.y - view.fp.rows.front().y) / design.layout.row_height));
    if (row >= view.fp.rows.size()) {
      throw std::runtime_error("placed cell outside rows: " + cell.name + " y " + std::to_string(result.y));
    }
    if (!apply_row_orientation(result, master, view.fp.rows[row].orientation)) {
      throw std::runtime_error("cell cannot use flipped row: " + cell.name);
    }
  } else if (!design.node_orientation.empty()) {
    result.orientation = physical_orientation(design.node_orientation[index]);
  }
  result.status = Status::PLACED;
  return result;
}
std::pair<double, double> Geometry_view::pin_offset(size_t pin) const {
  if (!legal_technology) {
    return {design.pin_offset_x[pin], design.pin_offset_y[pin]};
  }
  const auto node = design.pin2node[pin];
  if (view.pins[pin].instance == "PIN") {
    return {0, 0};
  }
  return placement_pin_offset(legal_technology->macros.at(view.cells[node].macro), view.pins[pin].pin, pose(node).orientation, legal_technology->dbu);
}
std::pair<double, double> Geometry_view::pin_position(size_t pin, std::pair<double, double> pin_offset) const {
  const auto node = design.pin2node[pin];
  if (!legal_technology) {
    return {design.node_x[node] + pin_offset.first, design.node_y[node] + pin_offset.second};
  }
  if (view.pins[pin].instance == "PIN") {
    // capture/make_arrays rebuilt terminals from the frame, not solver nodes.
    const auto& terminal = view.fp.terminals.at(view.terminal.at(view.pins[pin].pin));
    return {terminal.x, terminal.y};
  }
  return {std::llround(design.node_x[node]) + pin_offset.first, std::llround(design.node_y[node]) + pin_offset.second};
}
static void capture(View& v, const ph::Technology& tech, bool full, bool keep_macro_seed) {
  for (size_t i = 0; i < v.cells.size(); ++i) {
    auto& c = v.cells[i];
    if (c.locked || c.place.status == Status::FIXED || c.place.status == Status::LOCKED || (keep_macro_seed && v.design.node_macro[i])) {
      continue;
    }
    c.place.x = std::llround(v.design.node_x[i]);
    c.place.y = std::llround(v.design.node_y[i]);
    if (!tech.macros.at(c.macro).klass.starts_with("CORE") && !v.design.node_orientation.empty()) {
      c.place.orientation = physical_orientation(v.design.node_orientation[i]);
    }
    if (ph::soft_block(tech.macros.at(c.macro))) {
      // Not legalized: keep the GP position, clamped inside the placement core.
      const auto& l = v.design.layout;
      c.place.x = std::max<int64_t>(std::llround(l.xl), std::min<int64_t>(c.place.x, std::llround(l.xh) - c.place.width));
      c.place.y = std::max<int64_t>(std::llround(l.yl), std::min<int64_t>(c.place.y, std::llround(l.yh) - c.place.height));
    }
    if (full && tech.macros.at(c.macro).klass.starts_with("CORE")) {
      wished_row(v, c.place, v.design.layout.row_height);
      const auto row = static_cast<size_t>(std::llround((c.place.y - v.fp.rows.front().y) / v.design.layout.row_height));
      if (row >= v.fp.rows.size()) {
        throw std::runtime_error("placed cell outside rows: " + c.name + " y " + std::to_string(c.place.y));
      }
      if (!apply_row_orientation(c, tech, v.fp.rows[row].orientation)) {
        throw std::runtime_error("cell cannot use flipped row: " + c.name);
      }
    }
    c.place.status = Status::PLACED;
  }
  // Recompute offsets after changing rows/orientations and round GP coordinates
  // consistently with the graph that STA and subsequent exports will read.
  make_arrays(v, tech);
}
void capture(View& v, const ph::Technology& tech, bool full) { capture(v, tech, full, false); }
}  // namespace place_impl
namespace {
// synth.clock.tree.trunk_replant (route handoff): the GP rounds of final legalization move an installed clock tree's buffers
// with ordinary net edges, and a chain of trunk buffers slides along its two-pin nets toward the source. Each trunk buffer
// (one that drives another tree buffer) goes back to the position the stage started from (where the tree planned it), shifted
// by the mean move of the loads at the frontier below it (leaf buffers, gates, flops), so the trunk follows its sinks but
// keeps its planned spacing. The leaves stay where GP put them. The router gives every buffer its site.
struct Trunk_replant {
  size_t moved = 0;
  double total_um = 0, max_um = 0;
};
Trunk_replant replant_clock_trunk(const View& v, ph::Floorplan& frame, const ph::Floorplan& seed) {
  Trunk_replant out;
  const size_t n = std::min(v.cells.size(), frame.components.size());
  std::vector<char> tree(n, 0);
  std::vector<std::vector<size_t>> children(n);
  absl::flat_hash_map<std::string_view, size_t> seed_index;
  for (size_t i = 0; i < seed.components.size(); ++i) {
    seed_index.emplace(seed.components[i].name.view(), i);
  }
  for (size_t i = 0; i < n; ++i) {
    tree[i] = v.cells[i].node.attr(attrs::pcrs_clock_buffer).has();
  }
  for (const auto& [driver, sinks] : v.nets) {
    const auto d = v.cell.find(driver.instance);
    if (d == v.cell.end() || d->second >= n || !tree[d->second]) {
      continue;
    }
    for (const auto& sink : sinks) {
      if (const auto s = v.cell.find(sink.instance); s != v.cell.end() && s->second < n && s->second != d->second) {
        children[d->second].push_back(s->second);
      }
    }
  }
  const auto seed_of = [&](size_t i) -> const ph::Component* {
    const auto it = seed_index.find(frame.components[i].name.view());
    return it == seed_index.end() ? nullptr : &seed.components[it->second];
  };
  const auto trunk = [&](size_t i) { return tree[i] && std::ranges::any_of(children[i], [&](size_t c) { return tree[c]; }); };
  // Mean move of the frontier below each trunk buffer (memoized; a cycle cannot occur in a tree, the guard bounds it).
  std::vector<std::optional<std::array<double, 3>>> below(n);  // sum dx, sum dy, count
  std::vector<char> visiting(n, 0);
  std::function<std::array<double, 3>(size_t)> frontier = [&](size_t i) -> std::array<double, 3> {
    if (below[i]) {
      return *below[i];
    }
    std::array<double, 3> sum{};
    if (visiting[i]) {
      return sum;
    }
    visiting[i] = 1;
    for (const size_t c : children[i]) {
      if (trunk(c)) {
        const auto s = frontier(c);
        sum[0] += s[0];
        sum[1] += s[1];
        sum[2] += s[2];
      } else if (const auto* from = seed_of(c)) {
        sum[0] += double(frame.components[c].place.x - from->place.x);
        sum[1] += double(frame.components[c].place.y - from->place.y);
        sum[2] += 1;
      }
    }
    visiting[i] = 0;
    below[i] = sum;
    return sum;
  };
  for (size_t i = 0; i < n; ++i) {
    const auto* from = trunk(i) ? seed_of(i) : nullptr;
    if (!from) {
      continue;
    }
    const auto s = frontier(i);
    auto& p = frame.components[i].place;
    double dx = s[2] > 0 ? s[0] / s[2] : 0, dy = s[2] > 0 ? s[1] / s[2] : 0;
    int64_t x = std::llround(double(from->place.x) + dx);
    int64_t y = std::llround(double(from->place.y) + dy);
    x = std::clamp<int64_t>(x, int64_t(frame.die.xl), std::max<int64_t>(int64_t(frame.die.xl), int64_t(frame.die.xh) - p.width));
    y = std::clamp<int64_t>(y, int64_t(frame.die.yl), std::max<int64_t>(int64_t(frame.die.yl), int64_t(frame.die.yh) - p.height));
    const double d = double(std::abs(x - p.x) + std::abs(y - p.y)) / std::max<double>(1, frame.dbu);
    if (d > 0) {
      ++out.moved;
      out.total_um += d;
      out.max_um = std::max(out.max_um, d);
    }
    p.x = x;
    p.y = y;
  }
  return out;
}
// Settle constant sources after their functional users have finished moving.
// Search free row intervals, using actual oriented pin locations. Functional
// cells and fixed objects keep their final sites. The transaction falls back to
// the already legal frame if fragmented free space cannot fit every tie.
// Wished positions: the legalizer still gives every cell its site. A tie may share its spot with logic, but not with a macro, its margin or
// another moved tie: all the constant inputs that open into a closed channel have the same nearest spot. A tie that is almost as near to
// its load as possible stays, because the routing plan has seen it there.
void localize_tie_sites(View& v, const ph::Technology& tech, const liberty::Cell_library& library, bool preserve_imported_ties, bool wished = false) {
  std::set<std::string> masters;
  for (const auto& model : library.constants) {
    masters.insert(model.name);
  }
  // A shared imported source has no unique user to follow, unless all its loads
  // are inputs of one macro. Leave its GP/LG position alone, including any other
  // output of the same physical cell.
  std::set<std::string> shared_sources;
  if (preserve_imported_ties) {
    const auto one_macro = [&](const std::vector<Endpoint>& sinks) {
      const auto& user = sinks.front().instance;
      return user != "PIN" && !tech.macros.at(v.cells[v.cell.at(user)].macro).klass.starts_with("CORE")
             && std::ranges::all_of(sinks, [&](const auto& sink) { return sink.instance == user; });
    };
    for (const auto& [driver, sinks] : v.nets) {
      if (driver.instance != "PIN" && masters.contains(v.cells[v.cell.at(driver.instance)].macro) && sinks.size() > 1 && !one_macro(sinks)) {
        shared_sources.insert(driver.instance);
      }
    }
  }
  std::map<size_t, std::vector<Endpoint>> targets;
  std::map<size_t, std::vector<std::string>> outputs;
  for (const auto& [driver, sinks] : v.nets) {
    const auto label = driver.label();
    const bool tie = driver.instance != "PIN" && masters.contains(v.cells[v.cell.at(driver.instance)].macro);
    // Clock nets belong to the clock tree, except a tie on a clock pin: the tree has no domain for a constant, so the tie is
    // placed here like any other.
    if (v.ignored.pins.contains(label) && !tie) {
      continue;
    }
    if (tie) {
      if (shared_sources.contains(driver.instance)) {
        continue;
      }
      // Several loads are neighbours on one macro: the tie goes to their middle.
      const auto index = v.cell.at(driver.instance);
      const auto& cell = v.cells[index];
      if (!cell.locked && cell.place.status != Status::FIXED && cell.place.status != Status::LOCKED) {
        targets[index].insert(targets[index].end(), sinks.begin(), sinks.end());
        outputs[index].insert(outputs[index].end(), sinks.size(), driver.pin);
      }
    }
  }
  if (std::getenv("LHD_TIE_DEBUG")) {
    size_t constant_drivers = 0, locked = 0;
    for (const auto& [driver, sinks] : v.nets) {
      if (driver.instance != "PIN" && masters.contains(v.cells[v.cell.at(driver.instance)].macro)) {
        ++constant_drivers;
        const auto& cell = v.cells[v.cell.at(driver.instance)];
        locked += cell.locked || cell.place.status == Status::FIXED || cell.place.status == Status::LOCKED;
      }
    }
    std::fprintf(stderr, "tie localize: %zu constant masters, %zu constant drivers (%zu locked or fixed), %zu targets, wished %d\n", masters.size(),
                 constant_drivers, locked, targets.size(), int(wished));
  }
  if (targets.empty()) {
    return;
  }
  const auto owners = v.partitioned() ? chunk_membership(v, *v.chunk_homes) : std::vector<std::string_view>{};
  const auto is_macro = [&](const Cell& c) { return !tech.macros.at(c.macro).klass.starts_with("CORE"); };
  if (wished && std::ranges::none_of(v.cells, is_macro)) {
    // Without a macro a tie cell goes where its one load is, on the nearest row, without a free site; the
    // router gives it one. Left where it was seeded it can sit millimetres from its load.
    const auto& first = v.fp.rows.front();
    const auto rh = std::llround(tech.sites.at(first.site).height * tech.dbu);
    for (const auto& [index, sinks] : targets) {
      auto& cell = v.cells[index];
      double x = 0, y = 0;
      for (const auto& sink : sinks) {
        if (sink.instance == "PIN") {
          const auto& terminal = v.fp.terminals[v.terminal.at(sink.pin)];
          x += terminal.x;
          y += terminal.y;
        } else {
          const auto& user = v.cells[v.cell.at(sink.instance)];
          const auto [dx, dy] = placement_pin_offset(tech.macros.at(user.macro), sink.pin, user.place.orientation, tech.dbu);
          x += user.place.x + dx;
          y += user.place.y + dy;
        }
      }
      x /= double(sinks.size());
      y /= double(sinks.size());
      const int64_t xmax = std::max<int64_t>(first.x, first.x + first.count * first.step - cell.place.width);
      cell.place.x = std::clamp<int64_t>(std::llround(x - double(cell.place.width) / 2), first.x, xmax);
      const int64_t top = (v.fp.rows.back().y - first.y) / std::max<int64_t>(1, rh);
      cell.place.y = first.y + std::clamp<int64_t>(std::llround((y - double(first.y) - double(rh) / 2) / double(rh)), 0, top) * rh;
      v.design.node_x.at(index) = cell.place.x;
      v.design.node_y.at(index) = cell.place.y;
    }
    // Rebuilding the arrays would reorder the temporary multi-row anchors in a route handoff.
    return;
  }
  using Interval = std::pair<int64_t, int64_t>;
  std::vector<std::vector<Interval>> occupied(v.fp.rows.size());
  const auto rh = int64_t(std::llround(v.design.layout.row_height));
  const auto sw = int64_t(std::llround(v.design.layout.site_width));
  const auto mark = [&](const Cell& c) {
    const auto pad = is_macro(c) ? gcell::margin_for(v.macro_halos, c.name, v.halo_x, v.halo_y) : gcell::Macro_halo{};
    const auto bottom = c.place.y - pad.bottom;
    const auto top = c.place.y + c.place.height + pad.top;
    auto row = std::lower_bound(v.fp.rows.begin(), v.fp.rows.end(), bottom, [&](const auto& r, int64_t y) { return r.y + rh <= y; });
    for (; row != v.fp.rows.end() && row->y < top; ++row) {
      occupied[row - v.fp.rows.begin()].emplace_back(c.place.x - pad.left, c.place.x + c.place.width + pad.right);
    }
  };
  std::map<size_t, Ann_place> original;
  for (size_t i = 0; i < v.cells.size(); ++i) {
    if (targets.contains(i)) {
      original.emplace(i, v.cells[i].place);
    } else if (!wished || is_macro(v.cells[i])) {
      mark(v.cells[i]);
    }
  }
  const ph::Rect domain{v.design.layout.xl, v.design.layout.yl, v.design.layout.xh, v.design.layout.yh};
  for (const auto& exclusion : ph::placement_exclusions(blockage_frame(v), domain)) {
    if (exclusion.kind != ph::Placement_mask::hard) {
      continue;
    }
    const auto& r = exclusion.rect;
    auto row = std::lower_bound(v.fp.rows.begin(), v.fp.rows.end(), r.yl, [&](const auto& item, double y) { return item.y + rh <= y; });
    for (; row != v.fp.rows.end() && row->y < r.yh; ++row) {
      occupied[row - v.fp.rows.begin()].emplace_back(std::llround(r.xl), std::llround(r.xh));
    }
  }
  for (auto& row : occupied) {
    std::sort(row.begin(), row.end());
  }
  const auto output_offset = [&](size_t index, Orientation orientation) {
    double dx = 0, dy = 0;
    for (const auto& pin : outputs.at(index)) {
      const auto [px, py] = placement_pin_offset(tech.macros.at(v.cells[index].macro), pin, orientation, tech.dbu);
      dx += px;
      dy += py;
    }
    return std::pair{dx / outputs.at(index).size(), dy / outputs.at(index).size()};
  };
  const auto is_free = [&](const Ann_place& p) {
    for (size_t row = 0; row < occupied.size(); ++row) {
      const auto y = v.fp.rows[row].y;
      if (y < p.y + p.height && y + rh > p.y
          && std::ranges::any_of(occupied[row], [&](const Interval& taken) { return taken.first < p.x + p.width && taken.second > p.x; })) {
        return false;
      }
    }
    return true;
  };
  for (const auto& [index, sinks] : targets) {
    auto& cell = v.cells[index];
    double x = 0, y = 0;
    for (const auto& sink : sinks) {
      if (sink.instance == "PIN") {
        const auto& terminal = v.fp.terminals[v.terminal.at(sink.pin)];
        x += terminal.x;
        y += terminal.y;
      } else {
        const auto& user = v.cells[v.cell.at(sink.instance)];
        const auto [dx, dy] = placement_pin_offset(tech.macros.at(user.macro), sink.pin, user.place.orientation, tech.dbu);
        x += user.place.x + dx;
        y += user.place.y + dy;
      }
    }
    x /= sinks.size();
    y /= sinks.size();
    const auto bound = owners.empty() || owners[index].empty() ? std::nullopt : chunk_fence_box(v, *v.chunk_homes, index, owners[index]);
    if (bound) {
      x = std::clamp(x, bound->xl, bound->xh);
      y = std::clamp(y, bound->yl, bound->yh);
    }
    double best = INFINITY;
    auto chosen = cell.place;
    const auto cut = std::lower_bound(v.fp.rows.begin(), v.fp.rows.end(), y, [](const auto& row, double target) { return row.y < target; });
    size_t row_right = cut - v.fp.rows.begin();
    std::optional<size_t> row_left;
    if (row_right) {
      row_left = row_right - 1;
    }
    while (row_left || row_right < v.fp.rows.size()) {
      size_t row;
      if (row_left && (row_right == v.fp.rows.size() || std::abs(v.fp.rows[*row_left].y - y) <= std::abs(v.fp.rows[row_right].y - y))) {
        row = *row_left;
        if (*row_left) {
          --*row_left;
        } else {
          row_left.reset();
        }
      } else {
        row = row_right++;
      }
      const auto& r = v.fp.rows[row];
      // Rows are visited by increasing distance, so no farther row can improve
      // the current pin-distance bound once this conservative limit is crossed.
      if (std::abs(r.y - y) > best + cell.place.height) {
        break;
      }
      if ((bound && (r.y < bound->yl || r.y > bound->yh)) || r.y + cell.place.height > v.design.layout.yh
          || (r.orientation == Orientation::FS && !tech.macros.at(cell.macro).symmetry_x)) {
        continue;
      }
      const auto [dx, dy] = output_offset(index, r.orientation);
      std::vector<Interval> blocked;
      for (size_t j = row; j < occupied.size() && v.fp.rows[j].y < r.y + cell.place.height; ++j) {
        blocked.insert(blocked.end(), occupied[j].begin(), occupied[j].end());
      }
      std::sort(blocked.begin(), blocked.end());
      blocked.emplace_back(r.x + r.count * r.step, r.x + r.count * r.step);
      int64_t left = bound ? std::ceil(bound->xl) : r.x;
      const int64_t last = bound ? std::floor(bound->xh) : r.x + r.count * r.step - cell.place.width;
      for (const auto& [lo, hi] : blocked) {
        const auto right = std::min(lo - cell.place.width, last);
        const auto first_site = r.x + ((left - r.x + sw - 1) / sw) * sw;
        const auto last_site = r.x + int64_t(std::floor(double(right - r.x) / sw)) * sw;
        if (last_site >= first_site) {
          const auto candidate = std::clamp(r.x + int64_t(std::llround((x - dx - r.x) / sw)) * sw, first_site, last_site);
          const double cost = std::abs(candidate + dx - x) + std::abs(r.y + dy - y);
          if (cost < best) {
            best = cost;
            chosen.x = candidate;
            chosen.y = r.y;
            chosen.orientation = r.orientation;
          }
        }
        left = std::max(left, hi);
      }
    }
    if (!std::isfinite(best)) {
      for (const auto& [i, place] : original) {
        v.cells[i].place = place;
      }
      return;
    }
    if (wished) {
      const auto [dx, dy] = output_offset(index, cell.place.orientation);
      if (std::abs(cell.place.x + dx - x) + std::abs(cell.place.y + dy - y) <= best + 10 * double(rh) && is_free(cell.place)) {
        continue;
      }
    }
    cell.place = chosen;
    mark(cell);
  }
  if (wished) {
    // Update the optimizer only after every tie has a usable row. Rebuilding
    // the arrays here would reorder the temporary multi-row anchors.
    for (const auto& [index, old_place] : original) {
      v.design.node_x.at(index) = v.cells[index].place.x;
      v.design.node_y.at(index) = v.cells[index].place.y;
    }
    return;
  }
  // When nearby whitespace is exhausted, permit one bounded equal-footprint
  // exchange with a movable functional neighbor. This keeps the complete row
  // packing legal and limits collateral motion to four rows. Two passes revisit
  // tie users moved by an earlier exchange; explicit constraints never relax.
  const double movement_limit = 4 * rh;
  using Footprint = std::pair<int64_t, int64_t>;
  using Row_cells = std::map<int64_t, std::multimap<int64_t, size_t>>;
  std::map<Footprint, Row_cells> nearby;
  for (size_t i = 0; i < v.cells.size(); ++i) {
    const auto& c = v.cells[i];
    if (!targets.contains(i) && !masters.contains(c.macro) && !c.locked && c.place.status != Status::FIXED && c.place.status != Status::LOCKED
        && tech.macros.at(c.macro).klass.starts_with("CORE")) {
      nearby[{c.place.width, c.place.height}][c.place.y].emplace(c.place.x, i);
    }
  }
  for (int round = 0; round < 2; ++round) {
    bool moved = false;
    for (const auto& [index, sinks] : targets) {
      auto& tie = v.cells[index];
      const auto distance_to_users = [&](const Ann_place& place) {
        double cost = 0;
        for (size_t i = 0; i < sinks.size(); ++i) {
          const auto& sink = sinks[i];
          double x, y;
          if (sink.instance == "PIN") {
            const auto& terminal = v.fp.terminals[v.terminal.at(sink.pin)];
            x = terminal.x;
            y = terminal.y;
          } else {
            const auto& user = v.cells[v.cell.at(sink.instance)];
            const auto [dx, dy] = placement_pin_offset(tech.macros.at(user.macro), sink.pin, user.place.orientation, tech.dbu);
            x = user.place.x + dx;
            y = user.place.y + dy;
          }
          const auto [dx, dy] = placement_pin_offset(tech.macros.at(tie.macro), outputs.at(index)[i], place.orientation, tech.dbu);
          cost += std::abs(place.x + dx - x) + std::abs(place.y + dy - y);
        }
        return cost;
      };
      const auto original_cost = distance_to_users(tie.place);
      if (original_cost <= movement_limit) {
        continue;
      }
      size_t best = v.cells.size();
      double best_cost = original_cost;
      std::vector<size_t> candidates;
      const auto footprint = nearby.find({tie.place.width, tie.place.height});
      if (footprint == nearby.end()) {
        continue;
      }
      auto& rows = footprint->second;
      for (auto row = rows.lower_bound(tie.place.y - int64_t(movement_limit)); row != rows.end() && row->first <= tie.place.y + movement_limit; ++row) {
        const auto dx = int64_t(movement_limit) - std::abs(row->first - tie.place.y);
        for (auto cell = row->second.lower_bound(tie.place.x - dx); cell != row->second.end() && cell->first <= tie.place.x + dx; ++cell) {
          candidates.push_back(cell->second);
        }
      }
      // Keep the previous deterministic candidate tie break, independently of
      // the spatial index's row/site traversal order.
      std::sort(candidates.begin(), candidates.end());
      for (size_t i : candidates) {
        const auto& candidate = v.cells[i];
        if ((!owners.empty() && owners[i] != owners[index]) || targets.contains(i) || masters.contains(candidate.macro) || candidate.locked
            || candidate.place.status == Status::FIXED || candidate.place.status == Status::LOCKED || !tech.macros.at(candidate.macro).klass.starts_with("CORE")
            || candidate.place.width != tie.place.width || candidate.place.height != tie.place.height
            || std::abs(candidate.place.x - tie.place.x) + std::abs(candidate.place.y - tie.place.y) > movement_limit
            || (candidate.place.orientation == Orientation::FS && !tech.macros.at(tie.macro).symmetry_x)
            || (tie.place.orientation == Orientation::FS && !tech.macros.at(candidate.macro).symmetry_x)
            || std::any_of(sinks.begin(), sinks.end(), [&](const Endpoint& sink) { return sink.instance == candidate.name; })) {
          continue;
        }
        auto destination = candidate.place;
        destination.orientation = v.fp.rows.at((destination.y - v.fp.rows.front().y) / rh).orientation;
        const auto cost = distance_to_users(destination);
        if (cost + sw < best_cost) {
          best = i;
          best_cost = cost;
        }
      }
      if (best < v.cells.size()) {
        auto& other = v.cells[best];
        auto& old_row = rows.at(other.place.y);
        const auto [first, last] = old_row.equal_range(other.place.x);
        for (auto cell = first; cell != last; ++cell) {
          if (cell->second == best) {
            old_row.erase(cell);
            break;
          }
        }
        std::swap(tie.place.x, other.place.x);
        std::swap(tie.place.y, other.place.y);
        tie.place.orientation = v.fp.rows.at((tie.place.y - v.fp.rows.front().y) / rh).orientation;
        other.place.orientation = v.fp.rows.at((other.place.y - v.fp.rows.front().y) / rh).orientation;
        rows[other.place.y].emplace(other.place.x, best);
        moved = true;
      }
    }
    if (!moved) {
      break;
    }
  }
  make_arrays(v, tech);
}
}  // namespace
std::pair<int64_t, int64_t> placement_cell_halo(const Options& options, const physical::Site& site, int64_t dbu) {
  const auto macro = resolved_macro_halo(options, site.height);
  auto [hx, hy] = options.cell_halo.value_or(macro);
  return {macro_halo(hx, dbu, std::llround(site.width * dbu)), macro_halo(hy, dbu, std::llround(site.height * dbu))};
}
std::pair<int64_t, int64_t> placement_buffer_halo(const Options& options, const physical::Site& site, int64_t dbu) {
  return options.legroute_options.margin_repeaters ? std::pair<int64_t, int64_t>{} : placement_cell_halo(options, site, dbu);
}
void detail::install_handoff_io(dp::Design& design, std::vector<ph::Terminal>& signal_pins, size_t terminal_begin,
                                const std::vector<ph::Terminal>& measured_pins) {
  if (measured_pins.size() < signal_pins.size() || terminal_begin > design.node_x.size() || signal_pins.size() > design.node_x.size() - terminal_begin
      || design.node_y.size() != design.node_x.size()) {
    throw std::logic_error("planning handoff IOs do not match the placer terminal suffix");
  }
  for (size_t i = 0; i < measured_pins.size(); ++i) {
    const auto& pin = measured_pins[i];
    if (i < signal_pins.size()) {
      if (pin.name != signal_pins[i].name || pin.use == "POWER" || pin.use == "GROUND") {
        throw std::logic_error("planning handoff changed the signal IO prefix");
      }
    } else if (pin.use != "POWER" && pin.use != "GROUND") {
      throw std::logic_error("planning handoff appended an unmodelled signal IO");
    }
  }
  for (size_t i = 0; i < signal_pins.size(); ++i) {
    auto& signal = signal_pins[i];
    const auto& measured = measured_pins[i];
    signal.x = measured.x;
    signal.y = measured.y;
    signal.orientation = measured.orientation;
    signal.status = measured.status;
    signal.shapes = measured.shapes;
    design.node_x[terminal_begin + i] = measured.x;
    design.node_y[terminal_begin + i] = measured.y;
  }
}
DreamPlace::native::RoutePolicy resolve_route_policy(const Options& options, const Stage_route& stage) { return route_policy(options, stage); }
void initialize_route_tables() { initialize_flute_tables(); }
namespace {
// Terminal legalization's bin grid: an explicit legalize.bin.grid as given,
// else the routing grid, bounded for tiny cores.
void set_terminal_grid(const ph::Technology& tech, const ph::Floorplan& frame, const Options& options, int bins_x, int bins_y,
                       Terminal_legalize_options& terminal) {
  terminal.bins_x = bins_x;
  terminal.bins_y = bins_y;
  if (options.legalize_bins) {
    terminal.bins_x = terminal.bins_y = options.legalize_bins;
  } else {
    fit_terminal_legalize_grid(tech, frame, terminal);
  }
}
Multirow_options anchor_controls(const Options& options, const Terminal_legalize_options& terminal, std::map<std::string, int64_t> core_origins) {
  Multirow_options anchors;
  anchors.access = options.row_access ? &*options.row_access : nullptr;
  anchors.templates = &options.multirow_templates;
  anchors.occupancy = occupancy_controls(terminal);
  anchors.domains = terminal.domains;
  anchors.core_origins = std::move(core_origins);
  return anchors;
}
// Cell i and its netlist instance take `macro`, the rail twin of its master
// (same footprint and signal pins, the other PG rail stack).
void take_rail_twin(View& v, size_t i, const std::string& macro) {
  auto& c = v.cells[i];
  if (c.macro != macro) {
    change_custom_declaration(c.node, macro);
    c.macro = macro;
  }
}
}  // namespace
namespace place_impl {
// Region_options for the mesh: with cut = "ratio", the tracks a cut line crosses per micron come from the routing
// stack legroute routes on (the horizontal layers above the escape layer for a vertical line, the vertical ones for a
// horizontal line), so a split weighs the two axes by what the region can carry.
Region_options region_options_with_tracks(const ph::Technology& tech, const ph::Floorplan& fp, const Region_options& o, std::string_view route_layers) {
  Region_options ro = o;
  if (ro.merge_um == -1) {
    const auto site = fp.rows.empty() ? tech.sites.end() : tech.sites.find(fp.rows.front().site);
    if (site == tech.sites.end() || !(site->second.height > 0)) {
      throw std::invalid_argument("region.merge_um=auto requires a positive placement-row height");
    }
    ro.merge_um = kRegionMergeRows * site->second.height;
  }
  if (ro.cut == "ratio" && ro.h_tracks_per_um <= 0 && ro.v_tracks_per_um <= 0) {
    // Counted from the cell-pin metal, not the bottom of the LEF: the pin layer and the escape above it carry no through
    // wires, nor do the metals above the next five or outside the signal layers (route.layers, else the profile's).
    const auto signal = routing::signal_routing_layers(tech, route_layers);
    const auto pin = ph::routing_stack_base(tech);
    for (size_t k = pin + 2; k < std::min(pin + 7, tech.routing_layers.size()); ++k) {
      const auto& name = tech.routing_layers[k];
      const auto it = tech.layers.find(name);
      if (it == tech.layers.end() || std::ranges::find(signal, name) == signal.end()) {
        continue;
      }
      const auto& L = it->second;
      const bool h = L.direction == "HORIZONTAL";
      const double pitch = h ? (L.pitch_y > 0 ? L.pitch_y : L.pitch_x) : (L.pitch_x > 0 ? L.pitch_x : L.pitch_y);
      if (pitch > 0) {
        (h ? ro.h_tracks_per_um : ro.v_tracks_per_um) += 1.0 / pitch;
      }
    }
  }
  return ro;
}
}  // namespace place_impl
namespace {
// Each cell takes the master its component in frame has: the anchor prepass
// and the two-row ECO pick the rail twin a start needs. frame lists v.cells
// first, in order.
void adopt_rail_twins(View& v, const ph::Floorplan& frame) {
  for (size_t i = 0; i < v.cells.size(); ++i) {
    take_rail_twin(v, i, frame.components.at(i).macro);
  }
}
// Every placed multi-row cell with a rail twin takes the master the PG rails
// of its rows need (a restored placement keeps the netlist's template).
// Returns the cells switched.
size_t sync_rail_twins(View& v, const ph::Technology& tech, const Options& options) {
  if (options.multirow_templates.empty() || v.fp.rows.empty()) {
    return 0;
  }
  const Pg_rail_model rails(tech, v.fp);
  const auto rh = std::llround(tech.sites.at(v.fp.rows.front().site).height * tech.dbu);
  size_t switched = 0;
  for (size_t i = 0; i < v.cells.size(); ++i) {
    const auto& c = v.cells[i];
    const auto t = options.multirow_templates.find(c.macro);
    if (t == options.multirow_templates.end() || t->second.rail_twin.empty() || c.place.status == Status::UNPLACED || c.place.height <= rh) {
      continue;
    }
    std::vector<Orientation> rows;
    for (int64_t y = c.place.y; y < c.place.y + c.place.height; y += rh) {
      const auto row = std::find_if(v.fp.rows.begin(), v.fp.rows.end(),
                                    [&](const ph::Row& r) { return r.y == y && c.place.x >= r.x && c.place.x < r.x + r.count * r.step; });
      if (row == v.fp.rows.end()) {
        break;  // check_legality names a cell outside the rows
      }
      rows.push_back(row->orientation);
    }
    if (rows.size() * rh == size_t(c.place.height) && rails.fit(c.macro, c.place.orientation, rows) == Rail_fit::mismatch
        && rails.fit(t->second.rail_twin, c.place.orientation, rows) == Rail_fit::fit) {
      take_rail_twin(v, i, t->second.rail_twin);
      ++switched;
    }
  }
  return switched;
}
// ---- The adapter between the solver and gui::Session ---------------------------------------------------
// Pins and the action trace use node *names*; the scene maps them to this phase's solver indices.
// Keep chunk IO and detail-final region lanes tied to the same logical bit identity.
Bus_bit physical_bus_bit(const View& v, const ph::Technology& tech, const Endpoint& driver, const std::vector<Endpoint>& sinks) {
  Bus_bit identity;
  const auto named = [&](const Endpoint& endpoint) {
    const auto it = v.bus_names.find(endpoint);
    if (it == v.bus_names.end()) {
      return false;
    }
    identity = it->second;
    return true;
  };
  if (!named(driver)) {
    for (const auto& sink : sinks) {
      if (named(sink)) {
        break;
      }
    }
  }
  const auto fallback = [&](const Endpoint& endpoint) {
    if (identity.bit >= 0) {
      return;
    }
    if (endpoint.instance != "PIN") {
      const auto cell = v.cell.find(endpoint.instance);
      if (cell == v.cell.end() || tech.macros.at(v.cells[cell->second].macro).klass.starts_with("CORE")) {
        return;
      }
    }
    if (auto bit = indexed_bus_bit(endpoint.pin)) {
      if (endpoint.instance != "PIN") {
        bit->bus = endpoint.instance + "/" + bit->bus;
      }
      identity = *bit;
    }
  };
  fallback(driver);
  for (const auto& sink : sinks) {
    fallback(sink);
  }
  return identity;
}
// Project the physical netlist once, then GUI previews and density edits operate only on the quotient hypergraph.
// A tile is the smallest region that can move as a unit. Estimate local
// demand from the mapped pin count and the cut hyperedges. Hold the total
// logic reservation fixed, including when the next solve changes the cut.
std::map<std::string, double> tile_density_targets(const Chunk_model& model, const Chunk_plan& plan) {
  std::vector<Density_color> colors(model.objects.size());
  std::vector<int> tile(colors.size());
  for (size_t j = 0; j < plan.fine_tiles.size(); ++j) {
    for (int i : plan.fine_tiles[j].members) {
      tile[i] = j;
      const auto& o = model.objects[i];
      if (plan.density_source[i] == "design" && !o.macro && !o.fixed && o.id != "__ties" && o.area > 0) {
        colors[i] = {o.id, std::to_string(j), o.cells, o.area, plan.density[i]};
      }
    }
  }
  const auto nets = model.shared_nets();
  std::vector<double> cuts(colors.size());
  for (const auto& [ends, count] : nets) {
    if (std::ranges::any_of(ends, [&](int i) { return tile[i] != tile[ends.front()]; })) {
      for (int i : ends) {
        cuts[i] += double(count) / (ends.size() - 1);
      }
    }
  }
  auto groups = density_groups(colors, nets);
  const double tracks = std::min(model.tracks_per_dbu[0], model.tracks_per_dbu[1]);
  if (tracks <= 0) {
    return {};
  }
  for (auto& group : groups) {
    double pins = 0, external = 0, room = 0;
    for (int i : group.colors) {
      pins += model.objects[i].pins;
      external += cuts[i];
      room += colors[i].area / colors[i].density;
    }
    // Estimate one average cell span per local pin. An external pin
    // also needs an escape track across roughly half the group width.
    group.pressure = (pins / std::sqrt(double(group.cells)) + .5 * external) / (tracks * std::sqrt(room));
  }
  return density_proposal(colors, groups, true);
}

bool plan_color_chunks(View& v, const Options& options, const std::vector<Hint_scope>& scopes, const std::string& design, const ph::Technology& tech,
                       bool restored, const Result& source, std::optional<Chunk_macro_plan>& macro_plan) {
  const double dbu = tech.dbu;
  Chunk_model model;
  model.repeated_scopes = options.chunk_repeated_scopes;
  model.auto_scopes = options.chunk_auto_scopes
                      && (options.chunk_target || !options.chunk_manifest.empty()
                          || (options.completed_stage == Placement_stage::macro && !options.gui && v.cells.size() >= Learn_phase::large_frame));
  model.pack_scopes = options.chunk_pack_scopes;
  model.target_homes = options.chunk_target;
  if (v.cells.size() >= 2 * density_min_cells) {
    model.learn_work = options.chunk_learn_work;
  }
  model.spread = options.io_spread;
  model.signal_pitch_dbu = ph::signal_track_pitch(tech) * dbu;
  model.shape_rank = options.chunk_shape_rank;
  model.area_weight = options.chunk_area_weight;
  if (options.chunk_adaptive_aspect) {
    // Use the smallest physical flop in the library. A row is the length
    // reference for a purely combinational library without flop masters.
    const auto& lib = options.technology().cells;
    double area = std::numeric_limits<double>::infinity();
    for (const auto* family : {&lib.dffs, &lib.async_dffs}) {
      for (const auto& cell : *family) {
        const auto m = tech.macros.find(cell.name);
        if (m != tech.macros.end() && m->second.width > 0 && m->second.height > 0) {
          area = std::min(area, m->second.width * m->second.height);
        }
      }
    }
    model.flop_span_dbu = std::isfinite(area) ? std::sqrt(area) * dbu : v.design.layout.row_height;
  }
  model.connectivity = options.chunk_connectivity;
  model.learned_density = options.learned_density;
  model.prior_chunk_plan = options.density_reference;
  model.release_memory = !options.chunk_manifest.empty();
  std::map<std::string, std::pair<int, double>> layers;
  std::set<std::string> allowed_layers;
  if (!options.chunk_route_layers.empty()) {
    const auto& range = options.chunk_route_layers;
    auto split = range.find(':');
    auto lo = std::ranges::find(tech.routing_layers, range.substr(0, split));
    auto hi = std::ranges::find(tech.routing_layers, range.substr(split == std::string::npos ? 0 : split + 1));
    if (lo == tech.routing_layers.end() || hi == tech.routing_layers.end() || hi < lo) {
      throw std::invalid_argument("chunk.route_layers must name an ordered range of LEF routing layers");
    }
    allowed_layers.insert(lo, std::next(hi));
  }
  const auto contact_layers = options.io_layer_names(tech);
  for (const auto& track : v.fp.tracks) {
    if (!allowed_layers.empty() && !allowed_layers.contains(track.layer)) {
      continue;
    }
    auto it = tech.layers.find(track.layer);
    if (it == tech.layers.end() || !track.supported()) {
      continue;
    }
    int axis = it->second.direction == "VERTICAL";
    if (track.axis != (axis ? "X" : "Y")) {
      continue;
    }
    if (contact_layers.empty() || std::ranges::find(contact_layers, track.layer) != contact_layers.end()) {
      model.routing_patterns.push_back({track.layer, axis, double(track.start), double(track.step), track.count});
    }
    auto& entry = layers[track.layer];
    entry.first = axis;
    entry.second += static_cast<double>(track.count) / std::max(1., axis ? v.fp.die.xh - v.fp.die.xl : v.fp.die.yh - v.fp.die.yl);
  }
  if (!contact_layers.empty() && model.routing_patterns.empty()) {
    throw std::invalid_argument("synth.route.io_layers and synth.place.chunk.route_layers have no common IO tracks");
  }
  for (const auto& [name, layer] : layers) {
    model.tracks_per_dbu[layer.first] += layer.second;
    double pitch = 1. / layer.second;
    model.track_pitch = model.track_pitch ? std::min(model.track_pitch, pitch) : pitch;
  }
  // Cut terminals use one preferred layer per orientation. The sum
  // over the whole stack is available only after leaving the seam.
  if (model.flop_span_dbu > 0) {
    model.contact_grid = chunk_contact_grid(v.fp, tech, 1 - options.route_layer_adjustment);
  }
  for (const auto& t : v.fp.terminals) {
    if (t.use == "POWER" || t.use == "GROUND") {
      continue;
    }
    for (const auto& shape : t.shapes) {
      auto layer = layers.find(shape.layer);
      if (layer != layers.end()) {
        const double rate = layer->second.second * (1 - options.route_layer_adjustment);
        model.contact_tracks_per_dbu = model.contact_tracks_per_dbu > 0 ? std::min(model.contact_tracks_per_dbu, rate) : rate;
      }
    }
  }
  if (model.contact_tracks_per_dbu <= 0 && model.signal_pitch_dbu > 0) {
    model.contact_tracks_per_dbu = (1 - options.route_layer_adjustment) / model.signal_pitch_dbu;
  }
  auto& d = v.design;
  std::map<std::string, std::set<std::string>> modules;
  for (const auto& s : scopes) {
    std::string path;
    for (const auto& part : s.path) {
      if (!path.empty()) {
        path += '.';
      }
      path += part;
    }
    if (!path.empty()) {
      modules[s.module].insert(original_hierarchy_path(path));
    }
  }
  std::map<std::string, std::string> copies;
  for (const auto& [module, paths] : modules) {
    if (paths.size() > 1) {
      for (const auto& path : paths) {
        copies.emplace(path, module);
      }
    }
  }
  std::vector<int> owner(v.cells.size(), -1), pins;
  // Flattening inserts anonymous wrappers before real hierarchy. Drop those tokens from selectors
  // only when the logical spelling is unique, so two different colors never silently coalesce.
  std::map<std::pair<bool, std::string>, std::string> spellings;
  std::unordered_set<uint64_t> seen_groups;
  auto group_key = [](const Cell& c) {
    auto col = gu::Color_group::id_of(c.node);
    return col ? uint64_t(col) * 2 : uint64_t(gu::Placement_block::id_of(c.node)) * 2 + 1;
  };
  auto object_name = [](const Cell& c, bool macro) {
    return macro ? c.name.str() : gu::Color_group::has(c.node) ? std::string(gu::Color_group::text(c.node)) : c.block.str();
  };
  for (size_t i = 0; i < v.cells.size(); ++i) {
    if (d.placement_mask(i) != dp::PlacementMask::none) {
      continue;
    }
    const bool macro = d.node_macro[i];
    const auto& cell = v.cells[i];
    if (!macro && !seen_groups.insert(group_key(cell)).second) {
      continue;
    }
    auto remember = [&](bool is_macro) {
      auto raw = object_name(cell, is_macro);
      auto [it, added] = spellings.try_emplace({is_macro, gu::logical_hier_name(raw, true)}, raw);
      if (!added && it->second != raw) {
        it->second.clear();
      }
    };
    remember(macro);
    if (macro && gu::Color_group::has(cell.node)) {
      remember(false);
    }
  }
  absl::flat_hash_map<uint64_t, int> color_nodes;
  for (size_t i = 0; i < v.cells.size(); ++i) {
    if (d.placement_mask(i) != dp::PlacementMask::none) {
      continue;
    }
    const auto& c = v.cells[i];
    bool macro = d.node_macro[i];
    const double w = d.node_size_x[i], h = d.node_size_y[i];
    std::optional<Chunk_box> fixed;
    if (i >= static_cast<size_t>(d.num_movable)) {
      fixed = Chunk_box{d.node_x[i], d.node_y[i], d.node_x[i] + w, d.node_y[i] + h};
    }
    const auto group = group_key(c);
    if (!macro) {
      if (auto it = color_nodes.find(group); it != color_nodes.end()) {
        owner[i] = it->second;
        model.add_member(owner[i], w, h, fixed);
        continue;
      }
    }
    auto raw = object_name(c, macro);
    auto normalized = gu::logical_hier_name(raw, true);
    std::string id = spellings.at({macro, normalized}).empty() ? raw : normalized;
    std::string scope, module;
    // Prefer the outermost repeated module: two whole cores are a better reusable unit than each nested ALU.
    auto path = original_hierarchy_path(id);
    for (auto at = path.find('.'); at != path.npos; at = path.find('.', at + 1)) {
      auto it = copies.find(path.substr(0, at));
      if (it != copies.end()) {
        std::tie(scope, module) = *it;
        break;
      }
    }
    owner[i] = model.cell(std::move(id), std::move(scope), std::move(module), macro, w, h, fixed);
    model.objects[owner[i]].worker_memory = macro && gu::type_op_of(c.node) == Ntype_op::Memory;
    // Native placement pads movable macros in both in-process and exported
    // solves. Only exported workers also release fixed memory poses.
    if (macro && (!fixed || (model.objects[owner[i]].worker_memory && !options.chunk_manifest.empty()))) {
      model.objects[owner[i]].worker_halo = {d.node_halo_x.empty() ? 0 : d.node_halo_x[i], d.node_halo_y.empty() ? 0 : d.node_halo_y[i]};
    }
    if (macro) {
      auto& color = model.objects[owner[i]].color_id;
      if (gu::Color_group::has(c.node)) {
        auto group_name = object_name(c, false);
        auto logical = gu::logical_hier_name(group_name, true);
        color = spellings.at({false, logical}).empty() ? group_name : logical;
      }
      auto master = tech.macros.find(c.macro);
      if (master != tech.macros.end()) {
        auto& clipped = model.objects[owner[i]].route_blockage;
        for (const auto& [name, layer] : layers) {
          double area = 0;
          for (const auto& shape : master->second.obstructions) {
            if (shape.layer == name) {
              const auto& rule = shape.obstruction_rule;
              const auto box = shape.rect.expanded(rule.kind == ph::Obstruction_rule::spacing ? rule.microns : 0.);
              area += (box.xh - box.xl) * (box.yh - box.yl);
            }
          }
          const auto& m = master->second;
          double fraction = m.conservative_obstructions.contains(name) ? 1. : std::clamp(area / std::max(1e-12, m.width * m.height), 0., 1.);
          clipped[layer.first] += fraction * layer.second / model.tracks_per_dbu[layer.first];
        }
      }
    }
    if (!macro) {
      color_nodes.emplace(group, owner[i]);
    }
  }
  for (auto& rate : model.tracks_per_dbu) {
    rate *= 1 - options.route_layer_adjustment;
  }
  if (model.objects.empty()) {
    return false;
  }
  for (size_t n = 0; n + 1 < d.flat_net2pin_start.size(); ++n) {
    pins.clear();
    std::array<double, 2> anchor{};
    Chunk_box terminal_bounds{};
    size_t count = 0;
    for (auto j = d.flat_net2pin_start[n]; j < d.flat_net2pin_start[n + 1]; ++j) {
      auto ni = static_cast<size_t>(d.pin2node[d.flat_net2pin[j]]);
      if (ni < owner.size()) {
        if (owner[ni] >= 0) {
          pins.push_back(owner[ni]);
        }
      } else if (ni >= v.terminal_begin) {
        if (!count) {
          terminal_bounds = {d.node_x[ni], d.node_y[ni], d.node_x[ni], d.node_y[ni]};
        } else {
          terminal_bounds[0] = std::min(terminal_bounds[0], double(d.node_x[ni]));
          terminal_bounds[1] = std::min(terminal_bounds[1], double(d.node_y[ni]));
          terminal_bounds[2] = std::max(terminal_bounds[2], double(d.node_x[ni]));
          terminal_bounds[3] = std::max(terminal_bounds[3], double(d.node_y[ni]));
        }
        anchor[0] += d.node_x[ni];
        anchor[1] += d.node_y[ni];
        ++count;
      }
    }
    if (count) {
      anchor[0] /= count;
      anchor[1] /= count;
    }
    // A tie in its consumer's color usually vanishes from the quotient.
    // Retain any genuine crossing when a source serves multiple colors.
    const bool tie = !options.chunk_adaptive_aspect && options.chunk_manifest.empty() && generated_tie(v.drivers[n].instance.view());
    model.net(pins, !tie && (d.net_mask.empty() || d.net_mask[n]), count ? std::optional{anchor} : std::nullopt, v.drivers[n].label(),
              count > 1 ? std::optional{terminal_bounds} : std::nullopt, !tie && options.chunk_adaptive_aspect);
    if ((pins.size() > 1 || count) && (d.net_mask.empty() || d.net_mask[n])) {
      const auto it = v.nets.find(v.drivers[n]);
      if (it != v.nets.end()) {
        auto bit = physical_bus_bit(v, tech, it->first, it->second);
        if (bit.bit >= 0) {
          model.bus_bits.emplace(n, std::pair{std::move(bit.bus), bit.bit});
        }
      }
    }
  }
  // The floorplanner normally needs only color incidences. Resolve pin identities
  // only for an explicit interface comparison, and cache them across geometry previews.
  // Interned physical cell names live for the duration of this view.
  std::vector<int> last_home;
  Contact_taps last_taps;
  std::vector<std::string> last_keys;
  model.contact_keys = [&](const Chunk_plan& plan, const Contact_taps& taps) {
    if (last_home == plan.home && last_taps == taps) {
      return last_keys;
    }
    std::set<int> selected;
    for (auto [n, h] : taps) {
      selected.insert(h);
    }
    auto physical = [](const Name& n) {
      auto name = n.view();
      while (name.starts_with(gu::transparent_instance_prefix)) {
        auto dot = name.find('.');
        if (dot == name.npos) {
          break;
        }
        name.remove_prefix(dot + 1);
      }
      return name;
    };
    struct Scope {
      bool started = false;
      std::string_view common;
      std::unordered_set<std::string_view> names, duplicates;
    };
    std::map<int, Scope> key_scopes;
    for (size_t i = 0; i < owner.size(); ++i) {
      if (owner[i] < 0 || !selected.contains(plan.home[owner[i]])) {
        continue;
      }
      auto h = plan.home[owner[i]];
      auto& sc = key_scopes[h];
      auto name = physical(v.cells[i].name);
      auto dot = name.rfind('.');
      auto path = dot == name.npos ? std::string_view{} : name.substr(0, dot + 1);
      if (!sc.started) {
        sc.common = path;
        sc.started = true;
      } else if (!path.starts_with(sc.common)) {
        size_t at = 0, cut = 0;
        while (at < std::min(sc.common.size(), path.size()) && sc.common[at] == path[at]) {
          if (path[at] == '.') {
            cut = at + 1;
          }
          ++at;
        }
        sc.common = sc.common.substr(0, cut);
      }
      if (!sc.names.insert(name).second) {
        sc.duplicates.insert(name);
      }
    }
    std::vector<std::string> keys;
    keys.reserve(taps.size());
    for (auto [net, h] : taps) {
      const auto& sc = key_scopes.at(h);
      std::vector<std::string> ends;
      bool valid = !sc.common.empty();
      for (int at = d.flat_net2pin_start[net]; valid && at < d.flat_net2pin_start[net + 1]; ++at) {
        auto pin = d.flat_net2pin[at], ni = d.pin2node[pin];
        if (size_t(ni) >= owner.size() || owner[ni] < 0 || plan.home[owner[ni]] != h) {
          continue;
        }
        auto name = physical(v.cells[ni].name);
        if (sc.duplicates.contains(name) || v.pins[pin].pin.empty()) {
          valid = false;
          break;
        }
        auto rel = name.substr(sc.common.size()), master = v.cells[ni].macro.view(), signal = v.pins[pin].pin.view();
        ends.push_back(std::format("{}:{}{}:{}{}:{}", rel.size(), rel, master.size(), master, signal.size(), signal));
      }
      std::string key;
      if (valid) {
        std::sort(ends.begin(), ends.end());
        for (auto& e : ends) {
          key += e;
        }
      }
      keys.push_back(std::move(key));
    }
    last_home = plan.home;
    last_taps = taps;
    last_keys = keys;
    return keys;
  };
  const auto& l = d.layout;
  auto sizing = options.chunk_predictor ? *options.chunk_predictor : Chunk_predictor{};
  const auto solve = [&](const metadata::Bundle* b) {
    return model.plan({l.xl, l.yl, l.xh, l.yh}, l.site_width, l.row_height, options.chunk_memory_bytes, options.density, b, design, sizing);
  };
  auto input = options.gui ? std::make_shared<const metadata::Bundle>(options.gui->intent()) : options.metadata;
  // Generated plans remain provisional until a successful lesson selects
  // one. The normal planner validates the input key and home membership.
  if (options.learned_seed && options.learned_seed->die == v.fp.die && options.learned_seed->dbu == v.fp.dbu && options.accepted_chunk_plan && !options.gui) {
    rapidjson::Document saved;
    saved.Parse<rapidjson::kParseFullPrecisionFlag>(options.accepted_chunk_plan->c_str());
    if (saved.IsObject() && saved.HasMember("chunks") && saved["chunks"].IsArray() && saved["chunks"].Size() > 1) {
      auto replay = std::make_shared<metadata::Bundle>();
      if (input) {
        replay->merge(*input);
      }
      replay->replace(saved);
      input = replay;
      model.replay_learned_ports = true;
    }
  }
  if (input && input->select(chunk_guidance_class, design).empty()) {
    for (const auto& guidance : input->records().GetArray()) {
      if (guidance.HasMember("class") && guidance["class"].IsString() && guidance["class"].GetString() == std::string_view(chunk_guidance_class)
          && guidance.HasMember("design") && guidance["design"].IsString()) {
        livehd::diag::warn("pass.place", "chunk-guidance-design", "io")
            .msg("ignoring chunk guidance for '{}' while planning '{}'", guidance["design"].GetString(), design)
            .emit();
      }
    }
  }
  const auto& study = options.density_study;
  const bool collect = study && study->colors.empty() && v.cells.size() >= 2 * density_min_cells;
  const bool match = collect && !study->prior.empty() && model.learned_density.empty() && study->initial.empty() && !options.gui
                     && (!input || input->select(chunk_plan_class, design).empty());
  if (match) {
    study->identify(v, options, model, owner);
    for (size_t i = 0; i < study->keys.size(); ++i) {
      if (auto it = study->prior.find(std::to_string(study->keys[i])); study->keys[i] && it != study->prior.end()) {
        model.learned_density.emplace(model.objects[i].id, it->second);
      }
    }
  } else if (study) {
    // A new measurement overrides just the colors in the proposal.
    model.learned_density.insert(study->initial.begin(), study->initial.end());
  }
  Chunk_plan plan;
  try {
    try {
      plan = solve(input.get());
    } catch (const Chunk_plan_infeasible&) {
      if (!match || model.learned_density.empty()) {
        throw;
      }
      // A partial match no longer conserves the original total area.
      livehd::diag::outcome("pass.place", "fp-density-retry", "progress")
          .msg("prior densities for {} colors do not fit, retrying the configured targets", model.learned_density.size())
          .emit();
      model.learned_density.clear();
      plan = solve(input.get());
    }
  } catch (const Chunk_plan_infeasible& error) {
    if (!model.learned_density.empty() || !options.fp_partition_optional || options.explicit_chunk_gate
        || (input && !input->select(chunk_guidance_class, design).empty())) {
      throw;
    }
    livehd::diag::warn("pass.place", "fp-auto-no-cut", "unsupported")
        .msg("automatic floorplan partition for '{}' cannot fit its regions; continuing without rectangular homes", design)
        .note(error.what())
        .emit();
    return false;
  }
  if (model.learn_work > 0 && options.chunk_learn_density && model.learned_density.empty() && !plan.fine_tiles.empty()
      && (!input || input->select(chunk_plan_class, design).empty())) {
    model.learned_density = tile_density_targets(model, plan);
    if (!model.learned_density.empty()) {
      try {
        auto candidate = solve(input.get());
        // A small change in per-color space can discontinuously change
        // tile adjacency. Rank both legal plans with the same cost.
        const auto best = [](const Chunk_plan& p) { return std::ranges::min_element(p.tile_trials, {}, &Chunk_plan::Trial::score)->score; };
        if (!plan.tile_trials.empty() && !candidate.tile_trials.empty() && best(candidate) > best(plan)) {
          model.learned_density.clear();
          diag::outcome("pass.place", "tile-density-rejected", "progress").msg("keeping the lower-cost control tiling").emit();
        } else {
          plan = std::move(candidate);
        }
      } catch (const Chunk_plan_infeasible&) {
        model.learned_density.clear();
        diag::outcome("pass.place", "tile-density-rejected", "progress").msg("keeping the feasible control tiling after a density proposal").emit();
      }
    }
  }
  // On replay, measurements can update the next fresh plan. Applying a GUI
  // edit to this plan must still address the homes the user is looking at.
  sizing = plan.predictor;
  auto record = model.record(plan, design);
  if (collect) {
    study->collect(v, options, model, plan, owner);
  }
  // Keep the same automatic IO prototype across single-home trials.
  const bool passthrough
      = plan.chunks.size() == 1 && plan.fine_tiles.empty() && !options.explicit_chunk_gate && (!input || input->select(chunk_guidance_class, design).empty());
  std::vector<double> coarse_x, coarse_y;
  if (auto session = options.gui; session && !passthrough) {
    // Measured results belong to the accepted geometry. Never present an old
    // measurement as feedback on a drag, split, or changed boundary assignment.
    auto feedback = input ? input->select("livehd.placement.chunk_feedback", design) : std::vector<const rapidjson::Value*>{};
    auto display = [&](const rapidjson::Value& plan_record) {
      auto json = metadata::canonical(plan_record);
      if (feedback.empty()) {
        return json;
      }
      auto revision = std::format("{:016x}", hash_util::fnv1a64(json));
      rapidjson::Document view;
      view.CopyFrom(plan_record, view.GetAllocator());
      rapidjson::Value measured(rapidjson::kArrayType);
      for (const auto* r : feedback) {
        if (r->HasMember("plan_revision") && (*r)["plan_revision"].IsString() && (*r)["plan_revision"].GetString() == revision) {
          rapidjson::Value row(rapidjson::kObjectType);
          for (const char* field : {"id", "status", "reason", "hpwl_dbu", "peak_rss_bytes", "dbu_per_um", "worker_seconds", "boundary_contacts"}) {
            if (r->HasMember(field)) {
              row.AddMember(rapidjson::StringRef(field), rapidjson::Value((*r)[field], view.GetAllocator()), view.GetAllocator());
            }
          }
          measured.PushBack(row, view.GetAllocator());
        }
      }
      view.AddMember("local_placement", measured, view.GetAllocator());
      return metadata::canonical(view);
    };
    // Only the coarse objects cross the GUI process boundary at this gate.
    auto scene = std::make_shared<gui::Scene>();
    scene->phase = "fp";
    scene->design = design;
    scene->dbu_per_um = dbu;
    scene->die = {l.xl, l.yl, l.xh, l.yh};
    scene->frame_die = scene->die;
    scene->site_width = l.site_width;
    scene->row_height = l.row_height;
    {
      // The dead-space raster of `geometry` needs a pitch (a whole number of rows, at most 512 cells per axis, as
      // dead_space_limits gives the other scenes): this builder left it at the scene default of 1 DBU, and a 3.6 mm core
      // is then 1.3e13 raster cells.
      const double row = std::max(1.0, std::round(l.row_height));
      const double extent = std::max(l.xh - l.xl, l.yh - l.yl);
      scene->dead_pitch = row * std::max(1.0, std::ceil(extent / (row * 512)));
      scene->dead_narrow_x = (l.xh - l.xl) / 10;
      scene->dead_narrow_y = (l.yh - l.yl) / 10;
    }
    scene->floorplan_nets = model.shared_nets();
    scene->chunk_plan = display(record);
    for (size_t i = 0; i < model.objects.size(); ++i) {
      const auto& o = model.objects[i];
      const auto& b = plan.seeds[i];
      gui::Node node;
      node.name = (o.macro ? "macro:" : "color:") + o.id;
      node.kind = !o.macro ? gui::Kind::cell : o.fixed ? gui::Kind::fixed : gui::Kind::macro;
      node.w = o.macro ? o.width : std::min(std::sqrt(o.area / plan.density[i]), b[2] - b[0]);
      node.h = o.macro ? o.height : std::min(o.area / (plan.density[i] * node.w), b[3] - b[1]);
      node.movable = false;
      scene->cell_area += o.area;
      coarse_x.push_back(o.macro && o.fixed ? (*o.fixed)[0] : (b[0] + b[2] - node.w) / 2);
      coarse_y.push_back(o.macro && o.fixed ? (*o.fixed)[1] : (b[1] + b[3] - node.h) / 2);
      scene->nodes.push_back(std::move(node));
    }
    scene->build_index();
    session->begin_phase(scene, coarse_x.data(), coarse_y.data(), coarse_x.size());
    session->set_intent_provider([&](const std::string& json, const gui::Frame&, bool apply) {
      metadata::Bundle trial(json);
      auto next = solve(&trial);
      auto r = model.record(next, design);
      auto preview = display(r);
      if (apply) {
        plan = std::move(next);
        record = std::move(r);
      }
      return preview;
    });
    try {
      session->gate("fp", coarse_x.data(), coarse_y.data(), coarse_x.size(), {});
    } catch (...) {
      session->set_intent_provider({});
      throw;
    }
    session->set_intent_provider({});
  }
  v.set_chunk_plan(std::make_shared<const std::string>(metadata::canonical(record)));
  if (!options.output_dir.empty()) {
    metadata::Bundle out;
    out.replace(record);
    if (options.gui) {
      out.replace_selected(chunk_guidance_class, design, metadata::Bundle(options.gui->intent()));
    } else if (input) {
      out.replace_selected(chunk_guidance_class, design, *input);
    }
    if (options.chunk_predictor) {
      options.chunk_predictor->append_evidence(out);
    }
    out.write(options.output_dir + "/fp_chunks.json");
  }
  // Historical estimates may reproduce an explicitly requested layout. Admission
  // always uses the current model trained on actual observations.
  const auto& admission = options.chunk_predictor ? *options.chunk_predictor : plan.predictor;
  if (options.chunk_manifest.empty() && options.chunk_require_fit
      && (!plan.budget || !admission.covers(plan.counts) || admission.peak(plan.counts) > plan.budget || livehd::process_tree_rss(getpid()) > plan.budget)) {
    throw std::runtime_error(
        std::format("floorplan saved; refusing whole-design placement: coverage and measured/predicted memory must fit ({} "
                    "matching samples, estimate {} bytes, budget {} bytes)",
                    admission.samples, admission.peak(plan.counts), plan.budget));
  }
  const bool in_reservations
      = !model.learned_density.empty() || (options.density_study && options.density_study->in_reservations && options.density_study->groups.size() >= 2);
  // The last merge removes the internal ports, not the spread or macro slots.
  const bool local_macros = options.completed_stage == Placement_stage::macro && (plan.chunks.size() > 1 || !plan.fine_tiles.empty());
  if (options.chunk_manifest.empty() && ((passthrough && !in_reservations) || (restored && !local_macros))) {
    return false;
  }
  // Seed each occurrence in local coordinates. Fixed inputs (including replayed macro poses) are never moved.
  for (int i = 0; i < d.num_movable && static_cast<size_t>(i) < owner.size(); ++i) {
    if (owner[i] < 0 || restored) {
      continue;
    }
    const auto& o = model.objects[owner[i]];
    const auto& b = plan.seeds[owner[i]];
    const auto stable_name = gu::logical_hier_name(v.cells[i].name.view(), true);
    std::string_view key = stable_name;
    if (!o.instance.empty() && key.starts_with(o.instance + ".")) {
      key.remove_prefix(o.instance.size() + 1);
    }
    uint64_t h = hash_text(key);
    auto coord = [&](int k, double size) {
      const double frac = o.macro ? .5 : double(uint32_t(h >> (32 * k))) / double(UINT32_MAX);
      return std::round(b[k] + frac * std::max(0., b[k + 2] - b[k] - size));
    };
    d.node_x[i] = v.cells[i].place.x = coord(0, d.node_size_x[i]);
    d.node_y[i] = v.cells[i].place.y = coord(1, d.node_size_y[i]);
  }
  if (!options.chunk_manifest.empty()) {
    std::vector<std::string> names(owner.size());
    for (size_t i = 0; i < owner.size(); ++i) {
      if (owner[i] >= 0 && (options.chunk_only.empty() || plan.chunks[plan.home[owner[i]]].id == options.chunk_only)) {
        names[i] = v.cells[i].name.str();
      }
    }
    metadata::Bundle joined(input ? input->json() : "[]");
    if (options.gui) {
      joined.replace_selected(chunk_guidance_class, design, metadata::Bundle(options.gui->intent()));
    }
    joined.replace(record);
    std::vector<double> slack_ps;
    std::vector<std::array<double, 2>> windows;
    std::array<double, 4> wire_rc{};
    if (options.gp_rank && source.graph) {
      wire_rc = per_um(options.signal_wire(tech));
      const auto parasitics = estimate_rc(Geometry_view{v, d}, tech, options, nullptr, nullptr, nullptr, false);
      const auto& timer = options.chunk_timing ? options.chunk_timing : options.gp_rank;
      const auto fb = prects_data_timing(timer({source.graph, parasitics, v.ignored}), v.ignored);
      if (!fb.ranking()) {
        windows.resize(d.flat_net2pin_start.size() - 1, {INFINITY, INFINITY});
      }
      slack_ps.assign(d.flat_net2pin_start.size() - 1, INFINITY);
      for (size_t n = 0; n < slack_ps.size(); ++n) {
        for (int k = d.flat_net2pin_start[n]; k < d.flat_net2pin_start[n + 1]; ++k) {
          const auto& pin = v.pins.at(d.flat_net2pin[k]);
          const auto label = pin.label();
          if (fb.ranking()) {
            if (auto p = fb.ranking()->find(label); p && !p->clock && std::isfinite(p->slack)) {
              slack_ps[n] = std::min(slack_ps[n], p->slack * fb.time_unit_ps);
            }
          } else if (auto p = fb.find_label(label); p && !p->clock && p->slack && std::isfinite(*p->slack)) {
            if (*p->slack * fb.time_unit_ps < slack_ps[n]) {
              slack_ps[n] = *p->slack * fb.time_unit_ps;
              windows[n] = {p->arrival.value_or(INFINITY) * fb.time_unit_ps, p->required.value_or(INFINITY) * fb.time_unit_ps};
            }
          }
        }
      }
    }
    auto path = write_chunk_jobs(
        options.chunk_manifest, joined, model, plan, d, owner, names, design, dbu, options.iterations, options.threads, options.chunk_seed_detail,
        !options.route_handoff, options.chunk_require_fit, options.macro_pin_adjust, options.chunk_only, options.chunk_predictor.get(), slack_ps, wire_rc,
        windows, [&](int i) { return ph::orientation_name(v.cells[i].place.orientation); }, [&](int i) { return v.pins[i].pin.view(); });
    if (options.gui) {
      // UI state belongs to this plan revision and never changes packet identity.
      const auto selected = options.gui->selected_names();
      const std::set<std::string> wanted(selected.begin(), selected.end());
      rapidjson::Document focus(rapidjson::kObjectType);
      auto& alloc = focus.GetAllocator();
      rapidjson::Value members(rapidjson::kArrayType);
      std::map<int, std::string_view> physical_names;
      for (size_t j = 0; j < owner.size() && !wanted.empty(); ++j) {
        const int o = owner[j];
        if (o >= 0 && model.objects[o].macro && !names[j].empty() && (j < size_t(d.num_movable) || model.objects[o].worker_memory)) {
          physical_names.emplace(o, names[j]);
        }
      }
      for (size_t i = 0; i < model.objects.size() && !wanted.empty(); ++i) {
        const auto& obj = model.objects[i];
        const auto name = (obj.macro ? "macro:" : "color:") + obj.id;
        if (wanted.contains(name)) {
          rapidjson::Value row(rapidjson::kObjectType);
          row.AddMember("name", rapidjson::Value(obj.id.c_str(), alloc), alloc)
              .AddMember("macro", obj.macro, alloc)
              .AddMember("home", rapidjson::Value(plan.chunks.at(plan.home[i]).id.c_str(), alloc), alloc);
          if (const auto it = physical_names.find(i); it != physical_names.end()) {
            row.AddMember("physical_name", rapidjson::Value(it->second.data(), it->second.size(), alloc), alloc);
          }
          members.PushBack(row, alloc);
        }
      }
      const auto revision = std::format("{:016x}", hash_util::fnv1a64(metadata::canonical(record)));
      focus.AddMember("revision", rapidjson::Value(revision.c_str(), alloc), alloc).AddMember("members", members, alloc);
      const auto file = fs::path(path).parent_path() / "chunk-selection.json";
      std::ofstream out(file.string() + ".tmp");
      out.exceptions(std::ios::failbit | std::ios::badbit);
      out << metadata::canonical(focus);
      out.close();
      fs::rename(file.string() + ".tmp", file);
    }
    if (options.snapshots) {
      ph::Floorplan frame;
      snapshot_frame(frame, v);
      ph::write_def(frame, options.output_dir + "/chunk-plan.def");
    }
    throw Chunk_jobs_ready{path};
  }
  if (local_macros || plan.chunks.size() > 1) {
    std::vector<std::string> local_names(owner.size());
    for (size_t i = 0; i < owner.size(); ++i) {
      if (owner[i] >= 0) {
        const auto& obj = model.objects[owner[i]];
        const auto stable_name = gu::logical_hier_name(v.cells[i].name.view(), true);
        std::string_view name = stable_name;
        if (!obj.instance.empty() && name.starts_with(obj.instance + ".")) {
          name.remove_prefix(obj.instance.size() + 1);
        }
        local_names[i] = name;
      }
    }
    Chunk_seed_store seeds(options.chunk_seed_dir, Chunk_seed_store::parse_mode(options.chunk_seed_cache));
    std::function<void(std::string_view, int)> progress;
    if (options.gui && !passthrough) {
      progress = [&](std::string_view id, int iteration) {
        options.gui->set_note(std::format("Refining chunk {} seeds (iteration {})", id, iteration));
        gui::Stats stats;
        options.gui->poll(iteration, coarse_x.data(), coarse_y.data(), coarse_x.size(), stats);
      };
    }
    std::vector<uint8_t> flop_mask;
    if (options.chunk_learn_trials) {
      std::set<Name> flops;
      const auto& lib = options.technology().cells;
      for (const auto* family : {&lib.dffs, &lib.async_dffs}) {
        for (const auto& cell : *family) {
          flops.emplace(cell.name);
        }
      }
      flop_mask.resize(owner.size());
      for (size_t i = 0; i < owner.size(); ++i) {
        flop_mask[i] = owner[i] >= 0 && flops.contains(v.cells[i].macro);
      }
    }
    // Compare arrangements on the same eligible homes in the control
    // and its challengers. Density and cell studies have their own goals.
    const bool macro_only = options.learning_probe && options.completed_stage == Placement_stage::macro && options.learned_density.empty();
    const Chunk_learning learning{options.chunk_learn_trials, flop_mask, options.macro_snap, unsigned(options.quadratic_seed_rounds), macro_only};
    Chunk_refine_stats detail;
    if (!local_macros || learning.trials || seeds.enabled()) {
      detail = refine_chunk_seeds(d, model, plan, owner, local_names, options.iterations, options.threads, {}, std::nullopt,
                                  seeds.enabled() ? &seeds : nullptr, progress, learning);
    }
    if (macro_only && options.learn) {
      options.learn->macro_comparison = std::ranges::any_of(detail.decisions, [](const auto& decision) { return decision.action != "skipped"; });
    }
    for (const auto i : detail.learned) {
      v.chunk_learned.push_back(v.cells[i].name);
    }
    if (progress) {
      options.gui->set_note("");
    }
    for (int i = 0; i < d.num_movable && static_cast<size_t>(i) < owner.size(); ++i) {
      v.cells[i].place.x = std::llround(d.node_x[i]);
      v.cells[i].place.y = std::llround(d.node_y[i]);
    }
    if (!options.output_dir.empty()) {
      std::ofstream out(options.output_dir + "/chunk_refinement.json");
      std::string per_chunk;
      for (const auto& x : detail.decisions) {
        std::string id;
        for (const char ch : x.id) {
          id += (ch == '"' || ch == '\\') ? std::string{'\\', ch} : std::string{ch};
        }
        per_chunk
            += std::format(R"({}{{"id":"{}","action":"{}","stored":{},"shape_same":{},"ports_same":{},)"
                           R"("trials":{},"selected":"{}","macro_seeds":{},"flop_seeds":{}}})",
                           per_chunk.empty() ? "" : ",", id, x.action, x.stored, x.shape_same, x.ports_same, x.trials, x.selected, x.macro_seeds, x.flop_seeds);
      }
      if (!(out << std::format(
                R"({{"stage":"chunk_seed_refinement","placement_scope":"{}",)"
                R"("solved":{},"reused":{},"refined":{},"deferred":{},"peak_batch":{},"detailed":{},"persisted":{},"seed_cache":"{}","learned_ports_restored":{},"chunks":[{}]}})",
                local_macros ? "per_chunk" : "whole_design", detail.solved, detail.reused, detail.refined, detail.deferred, detail.peak_batch, false,
                detail.persisted, seeds.enabled() ? options.chunk_seed_cache : "off", plan.learned_ports_restored, per_chunk)
                << '\n')) {
        throw std::runtime_error("cannot write chunk refinement report");
      }
    }
    if (local_macros) {
      auto& local = macro_plan.emplace();
      local.model.objects = std::move(model.objects);
      for (auto& object : local.model.objects) {
        object.worker_memory = false;  // Imported fixed poses stay fixed in the integrated flow.
      }
      local.plan = std::move(plan);
      local.owners = std::move(owner);
      local.names = std::move(local_names);
    }
  }
  return !passthrough;
}
}  // namespace
namespace place_impl {
// The legal origin nearest to (wx, wy) for the macro of cell `self`: on the site/row lattice, its halo inside the core,
// the halo away from every kept standard cell and max(channel, both halos) away from every kept macro (the rule of the
// proxy packing), and then, like a packed proxy, on the routing tracks (a held macro whose signal pins miss them ends
// the run later). nullopt with the reason when there is none. `complete`: no macro is left for the placer to move.
std::optional<std::pair<int64_t, int64_t>> nearest_legal_macro_pose(const View& v, const ph::Technology& tech, const dp::Design& design, size_t self, double wx,
                                                                    double wy, int64_t hx, int64_t hy, const std::vector<Macro_keepout>& keep, bool complete,
                                                                    std::string& why, const std::vector<std::array<double, 4>>* regions) {
  const int64_t sw = std::llround(design.layout.site_width), rh = std::llround(design.layout.row_height);
  if (v.fp.rows.empty() || sw <= 0 || rh <= 0 || self >= v.cells.size() || !std::isfinite(wx) || !std::isfinite(wy)) {
    why = "no rows to place it on";
    return std::nullopt;
  }
  const auto component = [&](size_t i, int64_t x, int64_t y, Status status) {
    auto place = v.cells[i].place;
    place.x = x;
    place.y = y;
    place.width = std::llround(design.node_size_x[i]);
    place.height = std::llround(design.node_size_y[i]);
    if (!design.node_orientation.empty()) {
      place.orientation = physical_orientation(design.node_orientation[i]);
    }
    place.status = status;
    return ph::Component{v.cells[i].name, v.cells[i].macro, place};
  };
  const auto& row0 = v.fp.rows.front();
  const int64_t width = std::llround(design.node_size_x[self]), height = std::llround(design.node_size_y[self]);
  const int64_t x0 = row0.x + hx, x1 = row0.x + row0.count * sw - width - hx;
  const int64_t y0 = row0.y + hy, y1 = v.fp.rows.back().y + rh - height - hy;
  if (x1 < x0 || y1 < y0) {
    why = "it does not fit in the core with its halo";
    return std::nullopt;
  }
  std::vector<Macro_origin_box> obstacles, windows;
  // Touching an edge is legal. Convert open body intersections and closed
  // containment constraints to inclusive bounds on integer origins.
  if (regions) {
    for (const auto& r : *regions) {
      windows.push_back({int64_t(std::ceil(r[0])), int64_t(std::ceil(r[1])), int64_t(std::floor(r[2])) - width, int64_t(std::floor(r[3])) - height});
    }
    for (const auto& b : v.fp.blockages) {
      if (!b.soft) {
        for (const auto& r : b.rectangles) {
          obstacles.push_back(
              {int64_t(std::floor(r.xl)) - width + 1, int64_t(std::floor(r.yl)) - height + 1, int64_t(std::ceil(r.xh)) - 1, int64_t(std::ceil(r.yh)) - 1});
        }
      }
    }
  }
  std::vector<ph::Component> frame;
  for (const auto& k : keep) {
    if (k.cell == self || k.cell >= v.cells.size()) {
      continue;
    }
    const auto& master = tech.macros.at(v.cells[k.cell].macro);
    if (ph::soft_block(master)) {
      continue;  // a soft block may overlap macros
    }
    frame.push_back(component(k.cell, k.x, k.y, Status::FIXED));
    const bool standard = master.klass.starts_with("CORE");
    const int64_t sx = standard ? hx : std::max(v.channel_x, 2 * hx), sy = standard ? hy : std::max(v.channel_y, 2 * hy);
    const auto& p = frame.back().place;
    obstacles.push_back({p.x - sx - width + 1, p.y - sy - height + 1, p.x + p.width + sx - 1, p.y + p.height + sy - 1});
  }
  const auto admitted = [&](int64_t x, int64_t y) {
    if (!regions) {
      return true;
    }
    const ph::Rect body{double(x), double(y), double(x + width), double(y + height)};
    return (regions->empty() || std::ranges::any_of(*regions, [&](const auto& r) { return r[0] <= x && r[1] <= y && r[2] >= x + width && r[3] >= y + height; }))
           && std::ranges::none_of(
               v.fp.blockages, [&](const auto& b) { return !b.soft && std::ranges::any_of(b.rectangles, [&](const auto& r) { return r.overlaps(body); }); });
  };
  const auto snap = [](double want, int64_t lo, int64_t hi, int64_t origin, int64_t step) {
    const double sites = std::clamp((want - double(origin)) / double(step), -1e15, 1e15);
    return std::clamp<int64_t>(origin + std::llround(sites) * step, lo, hi);
  };
  const auto slot = nearest_free_slot(snap(wx, x0, x1, row0.x, sw), snap(wy, y0, y1, row0.y, rh), sw, rh, {x0, y0, x1, y1}, std::move(obstacles), windows);
  if (!slot) {
    why = "no free place for it in the core";
    return std::nullopt;
  }
  try {
    frame.push_back(component(self, slot->first, slot->second, Status::PLACED));
    const auto pdn = macro_pdn_alignment(v, tech);
    bool aligned = false;
    legalize_macro_tracks(tech, v.fp, frame, hx, hy, true, v.channel_x, v.channel_y, pdn ? &*pdn : nullptr, &aligned, complete, &v.off_track_macros);
    if (!admitted(frame.back().place.x, frame.back().place.y)) {
      // The nearest routing phase can be just across a chunk edge. Give the native track
      // legalizer the same bounding region as the site search for this body.
      const auto [x, y] = *slot;
      const auto box = std::ranges::find_if(*regions, [&](const auto& r) { return r[0] <= x && r[1] <= y && r[2] >= x + width && r[3] >= y + height; });
      if (box == regions->end()) {
        why = "routing tracks put the body inside a hard blockage";
        return std::nullopt;
      }
      ph::Floorplan layout;
      layout.dbu = v.fp.dbu;
      layout.die = v.fp.die;
      layout.rows = v.fp.rows;
      layout.tracks = v.fp.tracks;
      layout.terminals = v.fp.terminals;
      layout.blockages = v.fp.blockages;
      auto& excluded = layout.blockages.emplace_back();
      const auto& [xl, yl, xh, yh] = *box;
      const auto& core = design.layout;
      for (const ph::Rect r : {
               ph::Rect{core.xl, core.yl,      xl, core.yh},
               {     xh, core.yl, core.xh, core.yh},
               {     xl, core.yl,      xh,      yl},
               {     xl,      yh,      xh, core.yh}
      }) {
        if (!r.empty()) {
          excluded.rectangles.push_back(r);
        }
      }
      frame.back() = component(self, x, y, Status::PLACED);
      legalize_macro_tracks(tech, layout, frame, hx, hy, true, v.channel_x, v.channel_y, pdn ? &*pdn : nullptr, &aligned, complete, &v.off_track_macros);
      if (!admitted(frame.back().place.x, frame.back().place.y)) {
        why = "no legal routing track inside the accepted chunk";
        return std::nullopt;
      }
    }
    return std::pair{frame.back().place.x, frame.back().place.y};
  } catch (const std::exception& error) {
    why = error.what();
    return std::nullopt;
  }
}
}  // namespace place_impl
namespace {
// synth.place.macro.affinity (macro_affinity.hpp): optimizer-only pair anchors between the movable macros of the
// macro-stage GP, traced from the netlist's macro-to-macro dataflow.
Macro_affinity_report trace_macro_affinity(const View& v, const Options& options) {
  const auto& d = v.design;
  std::set<Name> sequential;
  const auto& library = options.technology().cells;
  for (const auto* family : {&library.dffs, &library.async_dffs, &library.latches}) {
    for (const auto& cell : *family) {
      sequential.emplace(cell.name);
    }
  }
  std::vector<Affinity_kind> kind(d.node_x.size(), Affinity_kind::blocked);
  for (size_t i = 0; i < kind.size(); ++i) {
    if (i >= v.terminal_begin) {
      kind[i] = Affinity_kind::io;
    } else if (static_cast<int>(i) < d.num_movable && i < v.cells.size() && d.placement_mask(i) == dp::PlacementMask::none) {
      kind[i] = !d.node_macro.empty() && d.node_macro[i] ? Affinity_kind::macro
                : sequential.contains(v.cells[i].macro)  ? Affinity_kind::reg
                                                         : Affinity_kind::logic;
    }
  }
  const size_t nets = d.flat_net2pin_start.empty() ? 0 : d.flat_net2pin_start.size() - 1;
  std::vector<std::uint8_t> undirected(nets, 0);
  for (size_t n = 0; n < nets && n < v.drivers.size(); ++n) {
    undirected[n] = v.undirected_edges.contains(v.drivers[n]);
  }
  return macro_affinity(d, kind, undirected, options.macro_affinity);
}

size_t install_macro_affinity(View& v, const Options& options) {
  const auto started = std::chrono::steady_clock::now();
  auto& d = v.design;
  const auto report = trace_macro_affinity(v, options);
  d.pair_anchors = macro_affinity_anchors(report);
  const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
  if (!options.output_dir.empty()) {
    std::string pairs;
    for (const auto& p : report.pairs) {
      pairs += std::format(R"({}{{"a":"{}","b":"{}","stages":{},"hops":{},"nets":{},"bits":{:.4f},"weight":{:.4f}}})", pairs.empty() ? "" : ",",
                           v.cells.at(p.first).name.str(), v.cells.at(p.second).name.str(), p.stages, p.hops, p.nets, p.bits, p.weight);
    }
    fs::create_directories(options.output_dir);
    std::ofstream out(options.output_dir + "/macro_affinity.json");
    out << std::format(
        R"({{"macros":{},"anchors":{},"real_nets":{},"total_weight":{:.4f},"scale":{:.6f},"visits":{},"truncated":{},"seconds":{:.4f},"pairs":[{}]}})",
        report.macros, d.pair_anchors.size(), report.real_nets, report.total_weight, report.scale, report.visits, report.truncated, seconds, pairs)
        << '\n';
    if (!out) {
      throw std::runtime_error("cannot write macro affinity report");
    }
  }
  return d.pair_anchors.size();
}
// Called after FP has published its plan. Only movable hard macros participate. Existing fixed bodies,
// exclusions, IO contracts and the accepted chunk plan remain inputs to the macro stage. Returns false (nothing
// changed, the stage places its macros freely) when there is nothing to seed: no movable hard macro, or an optional
// (workdir-trained) state that no longer fits this design. An explicit state that does not fit is an error.
bool install_macro_seed(View& v, const ph::Technology& tech, const Options& options, const std::string& design, bool movable) {
  auto& d = v.design;
  std::vector<size_t> macros;
  std::vector<std::string> colors, names;
  std::vector<std::array<double, 4>> boxes;  // Per-movable-node chunk bounds, with an empty box for an unassigned node.
  std::vector<Macro_keepout> held;
  const bool per_chunk = v.partitioned();
  for (size_t i = 0; i < v.cells.size(); ++i) {
    const auto& c = v.cells[i];
    if (planned_hard_macro(c, tech)) {
      macros.push_back(i);
    }
    if (i >= size_t(d.num_movable)) {
      held.push_back({i, c.place.x, c.place.y});
    } else if (!options.macro_replay_poses) {
      colors.emplace_back(gu::Color_group::has(c.node) ? gu::Color_group::text(c.node) : std::string_view{});
      names.emplace_back(d.node_macro[i] ? c.name.str() : original_hierarchy_path(c.name));
      if (per_chunk) {
        const bool macro = d.node_macro[i];
        const auto key = macro ? c.name.view() : gu::Color_group::has(c.node) ? std::string_view(gu::Color_group::text(c.node)) : c.block.view();
        boxes.push_back(chunk_bounds(*v.chunk_homes, macro, key).value_or(std::array<double, 4>{}));
      }
    }
  }
  if (macros.empty() && !options.macro_replay_poses) {
    livehd::diag::warn("pass.place", "macro-seed-no-macros", "io")
        .msg("{} has no movable hard macro: macro seed {} places freely", design, options.macro_seed)
        .emit();
    return false;
  }
  std::stable_sort(macros.begin(), macros.end(), [&](size_t a, size_t b) { return d.node_size_x[a] * d.node_size_y[a] > d.node_size_x[b] * d.node_size_y[b]; });
  const std::vector<std::array<double, 4>> unrestricted;
  const auto regions_of = [&](const Cell& c) -> const std::vector<std::array<double, 4>>& {
    const auto home = per_chunk ? v.chunk_homes->member(true, c.name.view()) : std::string_view{};
    return home.empty() ? unrestricted : v.home_windows.at(std::string(home));
  };
  const auto inside = [](const Cell& c, int64_t x, int64_t y, const std::vector<std::array<double, 4>>& regions) {
    return regions.empty() || std::ranges::any_of(regions, [&](const auto& box) {
             return x >= box[0] && y >= box[1] && x + c.place.width <= box[2] && y + c.place.height <= box[3];
           });
  };
  // A saved state is checked whole before any cell moves, so a stale optional state leaves the frame untouched.
  std::vector<std::pair<int64_t, int64_t>> replay(v.cells.size());
  std::vector<Orientation> replay_orientation;
  if (options.macro_replay_poses) {
    replay_orientation.resize(v.cells.size());
    std::map<std::string, Macro_pose> saved;
    for (const auto& pose : *options.macro_replay_poses) {
      saved.emplace(pose.name, pose);
    }
    // An edit can give the generated wrappers in a name another number. Then the rest of the name decides, when no other memory has it.
    std::map<std::string, const Macro_pose*> renamed;
    size_t expected = macros.size();
    if (options.macro_replay_last) {
      // The last placement also names the macros that the design itself fixes.
      expected = static_cast<size_t>(std::ranges::count_if(v.cells, [&](const auto& c) { return ph::hard_macro(tech.macros.at(c.macro)); }));
      for (const auto& [name, pose] : saved) {
        const auto [entry, fresh] = renamed.emplace(gu::logical_hier_name(name, true), &pose);
        entry->second = fresh ? entry->second : nullptr;
      }
    }
    std::set<const Macro_pose*> used;
    std::string why;
    if (options.macro_replay_last && v.fp.die != options.restart_seed->die) {
      why = "the core has another size";
    } else if (saved.size() != expected) {
      why = std::format("the state has {} macros, the design {}{}", saved.size(), expected, options.macro_replay_last ? "" : " movable ones");
    }
    for (const auto i : macros) {
      if (!why.empty()) {
        break;
      }
      const auto& c = v.cells[i];
      const Macro_pose* pose = nullptr;
      if (const auto it = saved.find(c.name.str()); it != saved.end()) {
        pose = &it->second;
      } else if (const auto other = renamed.find(gu::logical_hier_name(c.name.str(), true)); other != renamed.end()) {
        pose = other->second;
      }
      // A bank may mirror its pin face but may not change the footprint.
      // Validate the entire batch before changing any pose or pin offset.
      auto orientation = c.place.orientation;
      if (pose) {
        try {
          orientation = ph::parse_orientation(pose->orientation);
        } catch (const std::runtime_error&) {
          why = "invalid macro orientation for " + c.name;
          break;
        }
      }
      if (!pose || !used.insert(pose).second || pose->master != c.macro
          || (orientation != c.place.orientation
              && (ph::swaps_axes(orientation) != ph::swaps_axes(c.place.orientation) || !ph::orientation_allowed(tech.macros.at(c.macro), orientation)))) {
        why = "master, orientation or name mismatch for " + c.name;
        break;
      }
      const auto x = ph::rounded_dbu(pose->x_um * tech.dbu, 1e-6), y = ph::rounded_dbu(pose->y_um * tech.dbu, 1e-6);
      if (!x || !y) {
        why = "coordinate off the DBU grid for " + c.name;
        break;
      }
      const ph::Rect body{double(*x), double(*y), double(*x + c.place.width), double(*y + c.place.height)};
      if (std::ranges::any_of(v.fp.blockages,
                              [&](const auto& b) { return !b.soft && std::ranges::any_of(b.rectangles, [&](const auto& r) { return r.overlaps(body); }); })) {
        why = "overlap with a hard floorplan exclusion for " + c.name;
        break;
      }
      if (!inside(c, *x, *y, regions_of(c))) {
        why = "outside the accepted chunk for " + c.name;
        break;
      }
      replay[i] = {*x, *y};
      replay_orientation[i] = orientation;
    }
    if (!why.empty()) {
      if (!options.macro_seed_optional) {
        throw std::invalid_argument("saved macro seed no longer matches " + design + ": " + why);
      }
      if (options.macro_replay_last) {
        std::fprintf(stderr, "placement: the memories of the last run do not stay: %s\n", why.c_str());
        return false;
      }
      livehd::diag::warn("pass.place", "macro-seed-stale", "io")
          .msg("the workdir's trained macro arrangement no longer matches {} ({}): macros place freely; retrain with scripts/macro_seed.py", design, why)
          .emit();
      return false;
    }
  }
  std::vector<std::pair<double, double>> targets;
  if (!options.macro_replay_poses) {
    targets = macro_seed_targets(d, colors, names, options.macro_seed == "hierarchy-spread", boxes);
  }
  std::vector<Macro_pose> state;
  for (const auto i : macros) {
    auto& c = v.cells[i];
    const auto& regions = regions_of(c);
    if (options.macro_replay_poses) {
      std::tie(c.place.x, c.place.y) = replay[i];
      c.place.orientation = replay_orientation[i];
    } else {
      std::string why;
      auto [tx, ty] = targets[i];
      const auto slot = nearest_legal_macro_pose(v, tech, d, i, tx, ty, std::max(v.halo_x, v.plan_pad_x), std::max(v.halo_y, v.plan_pad_y), held,
                                                 i == macros.back(), why, &regions);
      if (!slot) {
        throw std::runtime_error("macro seed cannot place " + c.name + ": " + why);
      }
      std::tie(c.place.x, c.place.y) = *slot;
      if (!inside(c, c.place.x, c.place.y, regions)) {
        throw std::invalid_argument("macro seed outside accepted chunk for " + c.name);
      }
    }
    c.place.status = movable ? Status::PLACED : Status::FIXED;
    held.push_back({i, c.place.x, c.place.y});
    state.push_back({c.name.str(), c.macro.str(), ph::orientation_name(c.place.orientation), double(c.place.x) / tech.dbu, double(c.place.y) / tech.dbu});
  }
  make_arrays(v, tech);
  metadata::Bundle bundle;
  bundle.replace(macro_state(design, state));
  fs::create_directories(options.output_dir);
  bundle.write(options.output_dir + "/macro_seed.json");
  return true;
}

// Bind the lesson after FP has installed its chunk seeds and after any
// timing edits. A cell that became fixed or changed masters keeps its new pose.
// Only the quadratic initializer sees the extra anchors. GP sees ordinary
// movable nodes with their original fences, halos and alignment classes.
struct Learned_start {
  std::vector<std::uint8_t> anchors;
  size_t cells = 0, flops = 0, macros = 0;

  void apply(View& v, const ph::Technology& tech, const ph::Floorplan* seed) {
    if (!seed && v.chunk_learned.empty()) {
      return;
    }
    auto& d = v.design;
    anchors.resize(d.num_movable);
    for (const auto& name : v.chunk_learned) {
      if (auto i = v.cell.find(name); i != v.cell.end() && !d.legalization_fixed(i->second)) {
        anchors[i->second] = 1;
      }
    }
    if (!seed) {
      return;
    }
    for (const auto& input : seed->components) {
      const auto found = v.cell.find(input.name);
      if (found == v.cell.end() || d.legalization_fixed(found->second)) {
        continue;
      }
      const auto i = found->second;
      auto& c = v.cells[i];
      const auto& p = input.place;
      const bool stays = p.status == Status::FIXED;  // while the wires pull
      if (c.macro != input.macro || p.x < d.layout.xl || p.y < d.layout.yl || p.x + c.place.width > d.layout.xh || p.y + c.place.height > d.layout.yh) {
        continue;
      }
      if (d.node_macro[i]) {
        if (p.orientation != c.place.orientation) {
          if (ph::swaps_axes(p.orientation) || !ph::orientation_allowed(tech.macros.at(c.macro), p.orientation)) {
            continue;
          }
          dp::set_orientation_unchecked(d, i, native_orientation(p.orientation));
          c.place.orientation = p.orientation;
        }
        ++macros;
      } else {
        ++(stays ? flops : cells);
      }
      d.node_x[i] = c.place.x = p.x;
      d.node_y[i] = c.place.y = p.y;
      c.place.status = Status::PLACED;
      if (stays) {
        anchors[i] = 1;
      }
    }
    d.validate();
  }
};
}  // namespace
namespace place_impl {
// The objects of the placement that keep their place whatever the placer does (FIXED or LOCKED cells), except `self`.
std::vector<Macro_keepout> placed_keepouts(const View& v, size_t self) {
  std::vector<Macro_keepout> keep;
  for (size_t i = 0; i < v.cells.size(); ++i) {
    const auto& c = v.cells[i];
    if (i != self && (c.place.status == Status::FIXED || c.place.status == Status::LOCKED)) {
      keep.push_back({i, c.place.x, c.place.y});
    }
  }
  return keep;
}
}  // namespace place_impl
void check_legality(const ph::Technology& tech, const ph::Floorplan& fp, double halo_x, double halo_y, double channel_x, double channel_y) {
  check_geometry(tech, fp, {halo_x, halo_y}, {channel_x, channel_y}, {halo_x, halo_y});
  ph::check_implant_rules(tech, fp);
  ph::Cell_edge_rules(tech, fp.dbu).check(fp);
}
namespace {
void check_geometry(const ph::Technology& tech, const ph::Floorplan& fp, std::pair<double, double> halo, std::pair<double, double> channel,
                    std::pair<double, double> fixed_halo) {
  const auto [halo_x, halo_y] = halo;
  const auto [channel_x, channel_y] = channel;
  if (!std::isfinite(halo_x) || !std::isfinite(halo_y) || halo_x < 0 || halo_y < 0) {
    throw std::invalid_argument("invalid macro halo");
  }
  if (!std::isfinite(channel_x) || !std::isfinite(channel_y) || channel_x < 0 || channel_y < 0) {
    throw std::invalid_argument("invalid macro channel");
  }
  if (fp.rows.empty() || tech.dbu <= 0) {
    throw std::runtime_error("placement has no rows or invalid units");
  }
  // Raw DEF components carry no dimensions. Resolve them from LEF before
  // checking row coverage and overlap; zero-area rectangles are not evidence
  // of placement legality.
  if (std::any_of(fp.components.begin(), fp.components.end(), [](const auto& c) { return c.place.width == 0 || c.place.height == 0; })) {
    auto sized = fp;
    for (auto& c : sized.components) {
      if (c.place.width != 0 && c.place.height != 0) {
        continue;
      }
      const auto& master = tech.macros.at(c.macro);
      auto width = std::llround(master.width * tech.dbu), height = std::llround(master.height * tech.dbu);
      if (width <= 0 || height <= 0) {
        throw std::runtime_error("invalid LEF cell dimensions: " + c.macro);
      }
      if (ph::swaps_axes(c.place.orientation)) {
        std::swap(width, height);
      }
      if (c.place.width == 0) {
        c.place.width = width;
      }
      if (c.place.height == 0) {
        c.place.height = height;
      }
    }
    check_geometry(tech, sized, halo, channel, fixed_halo);
    return;
  }
  const bool has_die = fp.die.xh > fp.die.xl && fp.die.yh > fp.die.yl;
  const auto& site = tech.sites.at(fp.rows.front().site);
  const int64_t sw = std::llround(site.width * tech.dbu), rh = std::llround(site.height * tech.dbu);
  if (sw <= 0 || rh <= 0) {
    throw std::runtime_error("placement has invalid site dimensions");
  }
  int64_t xl = std::numeric_limits<int64_t>::max(), yl = xl;
  int64_t xh = std::numeric_limits<int64_t>::min(), yh = xh;
  std::map<int64_t, std::vector<const ph::Row*>> rows_at_y;
  for (const auto& row : fp.rows) {
    const double right = double(row.x) + double(row.count) * row.step;
    const double top = double(row.y) + rh;
    const auto s = tech.sites.find(row.site);
    if (s == tech.sites.end() || std::llround(s->second.width * tech.dbu) != sw || std::llround(s->second.height * tech.dbu) != rh
        || row.step != sw || row.count <= 0
        || (has_die && (row.x < fp.die.xl || row.y < fp.die.yl || right > fp.die.xh || top > fp.die.yh)) || right > std::numeric_limits<int32_t>::max()
        || top > std::numeric_limits<int32_t>::max()) {
      throw std::runtime_error("invalid physical row: " + row.name);
    }
    xl = std::min(xl, row.x);
    yl = std::min(yl, row.y);
    xh = std::max(xh, int64_t(right));
    yh = std::max(yh, int64_t(top));
    rows_at_y[row.y].push_back(&row);
  }
  for (auto& [y, segments] : rows_at_y) {
    if ((y - yl) % rh != 0) {
      throw std::runtime_error("physical row bands have inconsistent pitch");
    }
    std::sort(segments.begin(), segments.end(), [](auto a, auto b) { return a->x < b->x; });
    for (size_t i = 1; i < segments.size(); ++i) {
      if (segments[i - 1]->x + segments[i - 1]->count * sw > segments[i]->x) {
        throw std::runtime_error("physical row segments overlap");
      }
    }
  }
  if (std::any_of(fp.components.begin(), fp.components.end(), [&](const auto& c) { return ph::soft_block(tech.macros.at(c.macro)); })) {
    // Soft blocks (LEF CLASS BLOCK SOFT) only have to be placed inside the core:
    // they may overlap each other, macros and cells, and take no halo or channel.
    auto hard = fp;
    std::erase_if(hard.components, [&](const auto& c) {
      if (!ph::soft_block(tech.macros.at(c.macro))) {
        return false;
      }
      const auto& p = c.place;
      if (p.status == Status::UNPLACED || p.x < xl || p.y < yl || p.x + p.width > xh || p.y + p.height > yh) {
        throw std::runtime_error("soft block outside core/unplaced: " + c.name);
      }
      return true;
    });
    check_geometry(tech, hard, halo, channel, fixed_halo);
    return;
  }
  if (channel_x > 0 || channel_y > 0) {
    // Every pair of non-CORE bodies keeps the channel clear on at least one axis (touching is a violation).
    const auto cx = channel_dbu(channel_x, tech), cy = channel_dbu(channel_y, tech);
    std::vector<const ph::Component*> macros;
    for (const auto& c : fp.components) {
      if (ph::placement_mask(c, tech) == ph::Placement_mask::none && !tech.macros.at(c.macro).klass.starts_with("CORE")) {
        macros.push_back(&c);
      }
    }
    std::sort(macros.begin(), macros.end(), [](auto a, auto b) { return std::pair{a->place.x, a->name} < std::pair{b->place.x, b->name}; });
    for (size_t i = 0; i < macros.size(); ++i) {
      const auto& a = macros[i]->place;
      for (size_t j = i + 1; j < macros.size() && macros[j]->place.x < a.x + a.width + cx; ++j) {
        const auto& b = macros[j]->place;
        if (b.y < a.y + a.height + cy && a.y < b.y + b.height + cy) {
          if (!tech.overlap_layers.empty()) {
            const auto left = ph::placement_outline(tech, *macros[i], tech.dbu);
            const auto right = ph::placement_outline(tech, *macros[j], tech.dbu);
            const auto close = [&](const ph::Rect& r) {
              const ph::Rect expanded{r.xl - cx, r.yl - cy, r.xh + cx, r.yh + cy};
              return std::ranges::any_of(right, [&](const auto& q) { return expanded.overlaps(q); });
            };
            if (std::ranges::none_of(left, close)) {
              continue;
            }
          }
          throw std::runtime_error(std::format("macros closer than the {}x{} DBU macro channel: {}, {}", cx, cy, macros[i]->name, macros[j]->name));
        }
      }
    }
  }
  const auto hx = macro_halo(halo_x, tech.dbu, sw), hy = macro_halo(halo_y, tech.dbu, rh);
  const auto fixed_hx = macro_halo(fixed_halo.first, tech.dbu, sw), fixed_hy = macro_halo(fixed_halo.second, tech.dbu, rh);
  const ph::Rect core{double(xl), double(yl), double(xh), double(yh)};
  struct Occupied_piece {
    size_t owner;
    ph::Rect box;        // with the halo of a macro
    ph::Rect fixed_box;  // with the halo two fixed macros keep from each other
  };
  const auto fixed_macro = [&](size_t i) {
    const auto& c = fp.components[i];
    return (c.place.status == Status::FIXED || c.place.status == Status::LOCKED) && !tech.macros.at(c.macro).klass.starts_with("CORE");
  };
  std::vector<Occupied_piece> occupied;
  occupied.reserve(fp.components.size());
  const auto exclusions = ph::placement_exclusions(fp, {double(xl), double(yl), double(xh), double(yh)});
  std::vector<std::vector<size_t>> by_row((yh - yl + rh - 1) / rh);
  struct Hard_interval {
    ph::Rect rect;
    double prefix_xh;
  };
  std::vector<std::vector<Hard_interval>> hard_by_row(by_row.size());
  for (const auto& exclusion : exclusions) {
    if (exclusion.kind != ph::Placement_mask::hard) {
      continue;
    }
    const auto& r = exclusion.rect;
    for (size_t row = (r.yl - yl) / rh; row < hard_by_row.size() && yl + static_cast<int64_t>(row) * rh < r.yh; ++row) {
      hard_by_row[row].push_back({r, r.xh});
    }
  }
  for (auto& intervals : hard_by_row) {
    std::sort(intervals.begin(), intervals.end(), [](const auto& a, const auto& b) { return a.rect.xl < b.rect.xl; });
    for (size_t i = 1; i < intervals.size(); ++i) {
      intervals[i].prefix_xh = std::max(intervals[i].rect.xh, intervals[i - 1].prefix_xh);
    }
  }
  // PG rail parity of multi-row cells (pg_rails.hpp), built on first use.
  std::optional<Pg_rail_model> rails;
  for (size_t i = 0; i < fp.components.size(); ++i) {
    const auto& a = fp.components[i];
    if (a.place.status == Status::UNPLACED || a.place.x < xl || a.place.y < yl || a.place.x + a.place.width > xh || a.place.y + a.place.height > yh) {
      throw std::runtime_error("cell outside core/unplaced: " + a.name);
    }
    const auto& macro = tech.macros.at(a.macro);
    const bool standard = macro.klass.starts_with("CORE");
    if (standard) {
      const auto& p = a.place;
      if ((p.y - yl) % rh || p.height <= 0 || p.height % rh || p.width <= 0) {
        throw std::runtime_error("cell off row/site: " + a.name);
      }
      std::vector<Orientation> spanned;  // orientations of the rows it covers, bottom up
      for (int64_t y = p.y; y < p.y + p.height; y += rh) {
        const auto band = rows_at_y.find(y);
        std::optional<Orientation> containing;
        if (band != rows_at_y.end()) {
          for (const auto* row : band->second) {
            if ((containing = ph::row_site_at(tech, *row, macro, p.x, p.width, fp.dbu, fp.rows.front().site))) {
              break;
            }
          }
        }
        if (!containing) {
          throw std::runtime_error("cell outside row segments/off site: " + a.name);
        }
        if (p.height > rh) {
          spanned.push_back(*containing);
        }
        if (y != p.y) {
          continue;
        }
        const auto orientation = *containing;
        const bool mirrored_y
            = (orientation == Orientation::N && p.orientation == Orientation::FN) || (orientation == Orientation::FN && p.orientation == Orientation::N)
              || (orientation == Orientation::FS && p.orientation == Orientation::S) || (orientation == Orientation::S && p.orientation == Orientation::FS);
        if (p.orientation != orientation && !(macro.symmetry_y && mirrored_y)) {
          throw std::runtime_error("cell orientation differs from row: " + a.name);
        }
      }
      if (spanned.size() > 1) {
        // Match the anchor packer even for imported or edited placements.
        if (!rails) {
          rails.emplace(tech, fp);
        }
        std::string why;
        if (rails->fit(a.macro, p.orientation, spanned, &why) == Rail_fit::mismatch) {
          throw std::runtime_error("multi-row cell PG rails differ from its rows (rail parity): " + a.name + ": " + why);
        }
      }
    }
    const auto mask = ph::placement_mask(a, tech);
    if (mask == ph::Placement_mask::soft) {
      continue;
    }
    const bool ordinary = mask == ph::Placement_mask::none;
    const auto add_piece = [&](ph::Rect r) {
      const auto fixed_box = ordinary && !standard ? ph::Rect{r.xl - fixed_hx, r.yl - fixed_hy, r.xh + fixed_hx, r.yh + fixed_hy}.intersection(core) : r;
      if (ordinary && !standard && (hx || hy)) {
        r = {r.xl - hx, r.yl - hy, r.xh + hx, r.yh + hy};
        if (a.place.status == Status::FIXED || a.place.status == Status::LOCKED) {
          r = r.intersection(core);
        } else if (!core.contains(r)) {
          throw std::runtime_error("cell outside core/unplaced: " + a.name);
        }
      }
      const size_t id = occupied.size();
      occupied.push_back({i, r, fixed_box});
      for (size_t row = size_t((r.yl - yl) / rh); row < by_row.size() && yl + int64_t(row) * rh < r.yh; ++row) {
        if (a.place.status != Status::FIXED && a.place.status != Status::LOCKED) {
          const auto& intervals = hard_by_row[row];
          auto it = std::lower_bound(intervals.begin(), intervals.end(), r.xh, [](const auto& v, double x) { return v.rect.xl < x; });
          while (it != intervals.begin()) {
            --it;
            if (it->prefix_xh <= r.xl) {
              break;
            }
            if (r.overlaps(it->rect)) {
              throw std::runtime_error("cell overlaps hard placement blockage: " + a.name);
            }
          }
        }
        by_row[row].push_back(id);
      }
    };
    if (tech.overlap_layers.empty()) {
      add_piece({double(a.place.x), double(a.place.y), double(a.place.x + a.place.width), double(a.place.y + a.place.height)});
    } else {
      for (const auto& piece : ph::placement_outline(tech, a, tech.dbu)) {
        add_piece(piece);
      }
    }
  }
  for (auto& members : by_row) {
    std::ranges::sort(members, {}, [&](size_t id) { return occupied[id].box.xl; });
    for (size_t i = 0; i < members.size(); ++i) {
      const auto& a = occupied[members[i]];
      for (size_t j = i + 1; j < members.size() && occupied[members[j]].box.xl < a.box.xh; ++j) {
        const auto& b = occupied[members[j]];
        const bool both_fixed = fixed_macro(a.owner) && fixed_macro(b.owner);
        if (a.owner != b.owner && (both_fixed ? a.fixed_box.overlaps(b.fixed_box) : a.box.overlaps(b.box))) {
          throw std::runtime_error("overlapping cells: " + fp.components[a.owner].name + ", " + fp.components[b.owner].name);
        }
      }
    }
  }
}
}  // namespace
Options final_cell_options(const Options& options) {
  validate_cell_halo(options);
  if (!options.cell_halo) {
    return options;  // Unset must preserve every existing staged/default decision.
  }
  auto resolved = options;
  resolved.cell_stage = true;
  // A placed-context request must not re-enter fresh floorplan or macro optimization.
  if (resolved.cell_halo) {
    resolved.fp_place = false;
    resolved.fp_auto = false;
    resolved.final_cells = false;
    resolved.macro_mode = "none";
  }
  return resolved;
}
bool wished_positions(const Options& options) {
  return (options.route_handoff || (options.wished && options.optimization_pending)) && options.full && options.completed_stage == Placement_stage::final
         && !options.timing_seed && !options.retain_placement && !options.analyze_colors_only && !options.fp_place;
}
void check_placed_legality(const Result& result, const Options& options) {
  if (options.route_handoff) {
    return;  // the router owns the sites: until it has run the placement is not legal
  }
  if (options.wished && !result.cells_legal) {
    return;  // wished positions between steps: the one legalization is the final solve's
  }
  auto tech = options.technology().lef;
  if (result.graph) {
    memory_proxies(*result.graph, tech, options.liberty, options.legroute_options.route_layers);
    align_memory_proxy_pins(tech, result.floorplan);
  }
  check_legality(tech, result.floorplan, final_cell_options(options));
}
void check_legality(const ph::Technology& tech, const ph::Floorplan& fp, const Options& requested) {
  check_geometry(tech, fp, requested);
  ph::check_implant_rules(tech, fp);
  ph::Cell_edge_rules(tech, fp.dbu).check(fp);
}
namespace {
void check_geometry(const ph::Technology& tech, const ph::Floorplan& fp, const Options& requested) {
  const auto halo = resolved_macro_halo(requested, fp.rows.empty() ? 0 : tech.sites.at(fp.rows.front().site).height);
  check_macro_halo(tech, fp, requested, halo);
  const auto cell_halo = effective_halo(requested, halo);
  const auto [cx, cy] = macro_legality_channel(tech, component_masters(fp), requested);
  const std::pair channel{double(cx) / tech.dbu, double(cy) / tech.dbu};
  const auto tap_master = requested.handoff_taps ? placement_tech_profile(tech, requested).tap_master : std::string{};
  const auto physical_only_fixed = [&](const auto& c) {
    const auto& kind = tech.macros.at(c.macro).klass;
    return (c.place.status == Status::FIXED || c.place.status == Status::LOCKED)
           && (kind == "CORE WELLTAP" || kind == "CORE SPACER" || (!tap_master.empty() && c.macro == tap_master));
  };
  if (std::any_of(fp.components.begin(), fp.components.end(), physical_only_fixed)) {
    // Imported physical-only cells follow the same rule as generated handoff
    // taps and terminal legalization: halos protect logic, while every actual
    // body (including taps/spacers) must remain nonoverlapping.
    auto logical = fp;
    std::erase_if(logical.components, physical_only_fixed);
    check_geometry(tech, logical, cell_halo, channel, requested_halo(requested, cell_halo));
    check_geometry(tech, fp, {0, 0}, {0, 0}, {0, 0});
  } else {
    check_geometry(tech, fp, cell_halo, channel, requested_halo(requested, cell_halo));
  }
}
}  // namespace
// Area-weighted RMS movement, in density bins, of the movable cells since the
// previous timing checkpoint. Shared by the FP and macro GP checkpoints.
static double checkpoint_movement(const dp::Design& physical, const std::vector<Cell>& cells, const std::map<std::string, Point>& previous, int bins) {
  double movement = 0, area = 0;
  const double bin_x = (physical.layout.xh - physical.layout.xl) / bins;
  const double bin_y = (physical.layout.yh - physical.layout.yl) / bins;
  const size_t count = std::min(cells.size(), static_cast<size_t>(std::max(0, physical.num_movable)));
  for (size_t i = 0; i < count; ++i) {
    if (auto old = previous.find(cells[i].name); old != previous.end()) {
      const double cell_area = physical.node_size_x[i] * physical.node_size_y[i];
      movement += cell_area * (std::pow((physical.node_x[i] - old->second.first) / bin_x, 2) + std::pow((physical.node_y[i] - old->second.second) / bin_y, 2));
      area += cell_area;
    }
  }
  return area ? std::sqrt(movement / area) : 0;
}
// The same, with the previous positions by cell index (cells keep their order between checkpoints).
static double checkpoint_movement(const dp::Design& physical, const std::vector<Cell>& cells, const std::vector<Point>& previous, int bins) {
  double movement = 0, area = 0;
  const double bin_x = (physical.layout.xh - physical.layout.xl) / bins;
  const double bin_y = (physical.layout.yh - physical.layout.yl) / bins;
  const size_t count = std::min({cells.size(), static_cast<size_t>(std::max(0, physical.num_movable)), previous.size()});
  for (size_t i = 0; i < count; ++i) {
    const double cell_area = physical.node_size_x[i] * physical.node_size_y[i];
    movement += cell_area * (std::pow((physical.node_x[i] - previous[i].first) / bin_x, 2) + std::pow((physical.node_y[i] - previous[i].second) / bin_y, 2));
    area += cell_area;
  }
  return area ? std::sqrt(movement / area) : 0;
}
// Movement/budget gate shared by the FP and macro GP timing checkpoints. One
// budgeted update stays reserved for the final coordinates; rapid early motion
// is coalesced so the whole solve, not just its start, is timed.
static bool defer_timing_checkpoint(const Options& options, unsigned done, bool final, int iteration, int max_iterations, double movement) {
  if (options.fp_timing_movement <= 0 || !done || final) {
    return false;
  }
  const unsigned quota = std::max(1, int(std::ceil(double(options.fp_timing_max_updates - 1) * iteration / max_iterations)));
  return done >= quota || movement < options.fp_timing_movement;
}
namespace place_impl {
Result place_single_frame(hhds::Graph& source, hhds::GraphLibrary& library, const Options& requested, const std::function<void()>& release_source,
                          bool& notify_after_stage, const Options* probe_source) {
  // The netlist view and its frame (die, core, rows, IO pins, macros, ties), up to the placement cache.
  flow_trace::Step frame_step("frame");
  std::optional<Options> automatic_options;
  // A frame this run does not size (a fixed core, an imported floorplan) may need its GP target density resolved too.
  if (probe_source || requested.density_from_utilization || requested.halo_x == -1 || requested.halo_y == -1 || !requested.die.empty()
      || !requested.core.empty() || !requested.floorplan.empty() || !requested.seed_file.empty()) {
    automatic_options = requested;
    // Resolving geometry must not clone the caller's stateful callbacks.
    if (requested.after_stage) {
      automatic_options->after_stage = [&requested](Placement_stage stage, const Result& state) { return requested.after_stage(stage, state); };
    }
    if (requested.fp_evaluate) {
      automatic_options->fp_evaluate = [&requested](const Result& state) { return requested.fp_evaluate(state); };
    }
    if (requested.gp_rank) {
      automatic_options->gp_rank = [&requested](const Ranking_view& state) { return requested.gp_rank(state); };
    }
    if (requested.gp_rank_trees) {
      automatic_options->gp_rank_trees = [&requested](const Trees_view& state) { return requested.gp_rank_trees(state); };
    }
  }
  const auto& options = automatic_options ? *automatic_options : requested;
  std::shared_ptr<timeclosure::Gp_timing_session> native_session;
  const auto write_legal_acceptance = [&](const timeclosure::Legal_timing_check& check, bool final, bool reference_legal) {
    fs::create_directories(options.output_dir);
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
    json.StartObject();
    json.Key("reference_legal");
    json.Bool(reference_legal);
    json.Key("final_evaluated");
    json.Bool(final);
    json.Key("characterized_driver_boundary");
    json.Bool(options.native_gp_timing && options.native_gp_timing->driver.characterized_boundary);
    json.Key("bounded_driver_boundary");
    json.Bool(options.native_gp_timing && options.native_gp_timing->driver.bounded_boundary);
    json.Key("native_legalize_displacement_strength");
    json.Double(options.native_gp_timing ? options.native_gp_timing->legalization.displacement : 0);
    json.Key("native_legalize_net_strength");
    json.Double(options.native_gp_timing ? options.native_gp_timing->legalization.net : 0);
    json.Key("native_legalize_timing");
    json.Bool(options.native_gp_timing && options.native_gp_timing->legalize_timing_enabled());
    json.Key("native_timing_recalibrate_on_mismatch");
    json.Bool(options.native_gp_timing && options.native_gp_timing->recalibrate_on_mismatch);
    json.Key("supported_gp_updates");
    json.Uint64(check.supported_gp_updates);
    json.Key("response_interval_complete");
    json.Bool(check.response_interval_complete);
    json.Key("native_nonregression_pass");
    json.Bool(final && check.passed());
    const auto period = [&](const char* key, std::optional<double> value) {
      json.Key(key);
      if (value) {
        json.Double(*value);
      } else {
        json.Null();
      }
    };
    period("reference_period_ps", check.reference_period_ps);
    period("candidate_period_ps", check.candidate_period_ps);
    json.Key("reason");
    json.String(check.reason.c_str());
    json.Key("accepted_for_optimization");
    json.Bool(false);
    json.EndObject();
    std::ofstream report(options.output_dir + "/native_legal_timing.json");
    report << buffer.GetString() << '\n';
    if (!report) {
      throw std::runtime_error("cannot write native legal timing acceptance report");
    }
  };
  if (options.native_gp_buffering) {
    options.native_gp_buffering->validate();
    if (!options.native_gp_timing || !options.virtual_fillers) {
      throw std::invalid_argument("joint native buffering requires native timing and enabled virtual fillers");
    }
#if DREAMPLACE_NATIVE_DENSITY_RESERVATION_API < 2 || DREAMPLACE_NATIVE_PIN_TIMING_API < 3
    throw std::invalid_argument("joint native buffering requires native gap-force and density reservation APIs");
#endif
  }
  if (options.native_gp_timing) {
    options.native_gp_timing->validate();
    if (options.native_gp_timing->legal_output_guard && (!options.full || options.floorplan.empty())) {
      throw std::invalid_argument("native legal output guard requires a complete imported legal floorplan and full legalization");
    }
#if !defined(DREAMPLACE_NATIVE_PIN_TIMING_API)
    throw std::invalid_argument("native GP pin timing requires the DREAMPlace pin-timing API; published dependency lacks it");
#endif
    if (options.threads != 1 || options.fp_evaluate || options.whatif || options.after_stage || options.fp_resize || options.gp_search.enabled
        || options.vanished_memory || options.macro_transparency.enabled() || options.routability || options.fp_place || options.macro_mode != "none"
        || !options.cache_dir.empty() || options.retain_placement || options.timing_seed || options.cell_jump.depth > 1 || options.iterations <= 0
        || options.output_dir.empty() || !options.optimization_pending || !options.preserve_imported_ties || options.legalize_timing_strength > 0
        || options.satlegalize) {
      throw std::invalid_argument(
          "native GP pin timing experiment requires single-thread fixed-footprint final GP without legacy timing/repair, cache, "
          "graph/stage callbacks or resynthesis");
    }
  }
  validate_cell_halo(options);
  if (options.gp_observer_interval < 0 || (options.gp_observer && options.gp_observer_interval == 0)) {
    throw std::invalid_argument("GP observation requires a positive interval");
  }
  if (options.gp_observer_rc_verify && !options.gp_observer_rc_reuse) {
    throw std::invalid_argument("RC reuse verification requires checkpoint RC reuse");
  }
  if (options.final_timing_start < 0) {
    throw std::invalid_argument("final placement timing start must be nonnegative");
  }
  if (options.final_timing_schedule != "fixed" && options.final_timing_schedule != "late") {
    throw std::invalid_argument("final timing schedule must be fixed or late");
  }
  if (!std::isfinite(options.eco_connectivity_weight) || options.eco_connectivity_weight < 0 || options.eco_connectivity_weight > 100) {
    throw std::invalid_argument("ECO connectivity weight must be finite and between 0 and 100");
  }
  if (options.retain_placement && (!options.previous || options.timing_seed || options.fp_place || options.macro_mode != "none")) {
    throw std::invalid_argument("timing snapshot requires an explicit previous placement and no placement stages");
  }
  if (!(options.core_margin == -1 || (options.core_margin >= 0 && std::isfinite(options.core_margin)))) {
    throw std::invalid_argument("invalid generated core margin (microns >= 0, or -1 for auto)");
  }
  if (!(options.utilization > 0 && options.utilization < 1) || !(options.aspect > 0 && std::isfinite(options.aspect))
      || !(options.density > 0 && options.density <= 1) || options.iterations < 0 || options.bins < 2 || options.threads < 1
      || (options.route_bins && (options.route_bins < 2 || options.route_bins > 1024)) || options.legalize_bins < 0 || options.legalize_bins > 1024) {
    throw std::invalid_argument("invalid placement utilization/aspect/density/iteration/bin/thread settings");
  }
  if (!std::isfinite(options.halo_x) || !std::isfinite(options.halo_y) || (options.halo_x < 0 && options.halo_x != -1)
      || (options.halo_y < 0 && options.halo_y != -1)) {
    throw std::invalid_argument("invalid macro halo");
  }
  for (const auto* frame : {&options.die, &options.core}) {
    if (!frame->empty()
        && (frame->size() != 4 || !std::all_of(frame->begin(), frame->end(), [](double x) { return std::isfinite(x) && x >= 0; }) || (*frame)[2] <= (*frame)[0]
            || (*frame)[3] <= (*frame)[1])) {
      throw std::invalid_argument("synth.place.die/core expect nonnegative xl,yl,xh,yh microns with xh>xl and yh>yl");
    }
  }
  if (options.macro_mode != "none" && options.macro_mode != "h2d") {
    throw std::invalid_argument("macro placement mode must be none or h2d");
  }
  if (options.legalize_timing_corrections > 2) {
    throw std::invalid_argument("timing correction budget must be 0..2");
  }
  if (options.full && !options.optimization_pending && ((options.satlegalize && !options.satlegalize_route) || options.legalize_timing_corrections)) {
    throw std::invalid_argument("terminal legalization replaces local satlegalize/timing corrections");
  }
  if (!std::isfinite(options.legalize_timing_strength) || options.legalize_timing_strength < 0 || options.legalize_timing_strength > 99
      || !std::isfinite(options.legalize_timing_threshold) || options.legalize_timing_threshold < 0 || options.legalize_timing_threshold > 1) {
    throw std::invalid_argument("invalid timing legalization strength/threshold");
  }
  if (!std::isfinite(options.timing_max_weight) || options.timing_max_weight < 1 || options.timing_max_weight > max_net_weight
      || !std::isfinite(options.timing_smoothing) || options.timing_smoothing < 0 || options.timing_smoothing > 1 || options.fp_timing_max_updates < 2
      || !std::isfinite(options.timing_min_weight) || options.timing_min_weight <= 0 || options.timing_min_weight > 1 || !std::isfinite(options.timing_margin)
      || options.timing_margin < 0 || options.timing_margin > 1 || !std::isfinite(options.timing_exponent) || options.timing_exponent <= 0
      || options.timing_exponent > 8 || !std::isfinite(options.timing_pull) || options.timing_pull < 0 || options.timing_pull > max_net_weight
      || !std::isfinite(options.timing_spread_weight) || options.timing_spread_weight < 0 || options.timing_spread_weight > 1
      || options.macro_timing_interval < 0) {
    throw std::invalid_argument("invalid timing weight/smoothing/update budget");
  }
  for (const auto* stage : {&options.fp_route, &options.macro_route, &options.final_route}) {
    route_policy(options, *stage);
  }
  if (!std::isfinite(options.routability_macro_weight) || options.routability_macro_weight < 0 || !std::isfinite(options.routability_macro_range)
      || options.routability_macro_range <= 0 || options.routability_macro_range > 16) {
    throw std::invalid_argument("invalid macro routing pressure controls");
  }
  if (!std::isfinite(options.macro_cell_density_weight) || options.macro_cell_density_weight < 0) {
    throw std::invalid_argument("invalid macro cell density weight");
  }
  if (!std::isfinite(options.local_density_target)
      || (options.local_density_target != -1 && (options.local_density_target < 0 || options.local_density_target > 1))) {
    throw std::invalid_argument("local density target must be -1 (inherit) or in [0,1]");
  }
  if (!std::isfinite(options.macro_cell_density_reach) || options.macro_cell_density_reach <= 0) {
    throw std::invalid_argument("invalid macro cell density reach");
  }
  if (!std::isfinite(options.macro_filler_fraction) || options.macro_filler_fraction < 0 || options.macro_filler_fraction > 1) {
    throw std::invalid_argument("macro filler fraction must be in [0,1]");
  }
  if (options.virtual_filler_max_count < 0 || options.virtual_filler_max_count > 100000000 || !std::isfinite(options.virtual_filler_cell_scale)
      || options.virtual_filler_cell_scale <= 0 || !std::isfinite(options.virtual_filler_bin_fraction) || options.virtual_filler_bin_fraction <= 0
      || options.virtual_filler_bin_fraction > 1 || !std::isfinite(options.virtual_filler_fraction) || options.virtual_filler_fraction <= 0
      || options.virtual_filler_fraction > 2) {
    throw std::invalid_argument("invalid virtual filler budget");
  }
  if (!std::isfinite(options.macro_density_pull_weight) || options.macro_density_pull_weight < 0 || options.macro_density_pull_weight > 1
      || !std::isfinite(options.macro_density_pull_range) || options.macro_density_pull_range <= 0 || options.macro_density_pull_range > 32) {
    throw std::invalid_argument("invalid macro density pull controls");
  }
  if (!std::isfinite(options.stop_overflow) || options.stop_overflow < 0 || options.stop_overflow > 1 || !std::isfinite(options.initial_density_weight)
      || options.initial_density_weight <= 0) {
    throw std::invalid_argument("invalid density stopping/initial weight controls");
  }
  if (!std::isfinite(options.fp_timing_movement) || options.fp_timing_movement < 0) {
    throw std::invalid_argument("invalid FP timing movement threshold");
  }
  if (!std::isfinite(options.fp_attraction_outside) || options.fp_attraction_outside < 0) {
    throw std::invalid_argument("invalid floorplan outside-circle attraction stiffness");
  }
  if (options.fp_iterations < 0 || options.fp_timing_interval < 0 || options.fp_min_copies < 2 || options.fp_min_macros < 0 || options.fp_attraction <= 0
      || options.fp_repulsion <= 0 || (options.fp_place && options.macro_mode == "h2d")) {
    throw std::invalid_argument("invalid floorplan stage settings or incompatible H2D mode");
  }
  if (options.analyze_colors_only
      && (!options.fp_place || !options.fp_colors || options.fp_color_source == "synthesis" || options.final_cells || options.previous || options.timing_seed
          || options.retain_placement || !options.cache_dir.empty() || options.macro_mode != "none")) {
    throw std::invalid_argument("color analysis requires uncached physical FP colors without other placement modes");
  }
  if ((options.fp_color_source != "synthesis" && options.fp_color_source != "placement" && options.fp_color_source != "memory_first")
      || !std::isfinite(options.fp_color_minimum) || (options.fp_color_minimum < 0 && options.fp_color_minimum != -1)
      || !std::isfinite(options.fp_color_maximum) || options.fp_color_maximum <= 0 || options.fp_pin_interval < 1 || !std::isfinite(options.fp_pin_step)
      || options.fp_pin_step <= 0 || options.fp_pin_step > .5 || !std::isfinite(options.fp_pin_improvement) || options.fp_pin_improvement < 0
      || options.fp_pin_improvement >= 1) {
    throw std::invalid_argument("invalid FP color/pin adjustment controls");
  }
  if (options.macro_pin_interval < 1 || !std::isfinite(options.macro_pin_step) || options.macro_pin_step <= 0 || options.macro_pin_step > .5
      || !std::isfinite(options.macro_pin_improvement) || options.macro_pin_improvement < 0 || options.macro_pin_improvement >= 1) {
    throw std::invalid_argument("invalid macro pin adjustment controls");
  }
  for (double x : {options.fp_minimum, options.fp_attraction, options.fp_parent_weight, options.fp_parent_outside, options.fp_repulsion, options.fp_anchor,
                   options.fp_snap.alignment_tolerance, options.fp_snap.spacing_tolerance, options.fp_snap.spacing_penalty, options.fp_snap.symmetry_tolerance,
                   options.fp_snap.max_displacement}) {
    if (!std::isfinite(x) || x < 0) {
      throw std::invalid_argument("invalid floorplan coefficient");
    }
  }
  if (options.macro_snap_mode != "alignment" && options.macro_snap_mode != "symmetry") {
    throw std::invalid_argument("macro snap mode must be alignment or symmetry");
  }
  for (double value : {options.macro_snap_options.alignment_tolerance, options.macro_snap_options.spacing_tolerance, options.macro_snap_options.spacing_penalty,
                       options.macro_snap_options.symmetry_tolerance, options.macro_snap_options.max_displacement}) {
    if (!std::isfinite(value) || value < 0) {
      throw std::invalid_argument("invalid macro regularity control");
    }
  }
  if (!std::isfinite(options.fp_align_weight) || options.fp_align_weight < 0 || !std::isfinite(options.fp_align_sigma) || options.fp_align_sigma < 0
      || (options.fp_align_weight > 0 && (options.fp_align_start < 0 || options.fp_align_start >= options.fp_align_full))) {
    throw std::invalid_argument("invalid FP centroid alignment controls");
  }
  const bool macro_active = options.macro_mode == "h2d" && !options.timing_seed;
  if (macro_active && options.gui) {
    options.gui->set_note(
        "macro=h2d places macros and cells in one native solver run: there are no fp/macro/final GP gates here, "
        "only edit mode on its result. Use the default macro=none flow to stop and move macros in the macro phase.");
  }
  if (macro_active && !options.macro_legalize_cells) {
    throw std::invalid_argument("synth.place.macro=h2d requires synth.place.macro.legalize_cells=true (its solver uses Abacus)");
  }
  if (macro_active
      && (options.automatic_bins || options.exact_macro_density || options.scale_macro_density || options.adaptive_density || options.routability
          || options.macro_overlap_weight || options.macro_jitter || options.schedule_iterations || options.io_iterations)) {
    throw std::invalid_argument("native repulsion experiment controls currently require synth.place.macro=none");
  }
  if (!std::isfinite(options.cohesion) || options.cohesion < 0 || (macro_active && options.cohesion > 0)) {
    throw std::invalid_argument("cohesion requires a nonnegative coefficient and plain placement mode");
  }
  if (macro_active && !options.full) {
    throw std::invalid_argument("H2D requires full placement mode");
  }
  if ((options.macro_align_weight > 0 || options.macro_snap || options.macro_pin_adjust) && macro_active) {
    throw std::invalid_argument("alignment/snap/pin adjustment require plain macro placement mode");
  }
  for (double value : {options.macro_align_weight, options.macro_align_sigma, options.macro_align_overlap_boost, options.macro_snap_tolerance}) {
    if (!std::isfinite(value) || value < 0) {
      throw std::invalid_argument("invalid macro alignment/snap coefficient");
    }
  }
  if ((options.macro_align_weight > 0 && (options.macro_align_start < 0 || options.macro_align_full <= options.macro_align_start))
      || options.macro_snap_weight <= 0 || options.macro_snap_weight > 1000000 || (options.macro_snap && !options.full)) {
    throw std::invalid_argument("invalid macro alignment/snap schedule or legalization mode");
  }
  options.macro_parameters.validate();
  if (options.lefs.empty()) {
    throw std::runtime_error("no LEF inputs");
  }
  auto tech = options.technology().lef;
  // Only features that need process policy resolve the technology profile.
  const ph::Tech_profile* tech_profile = nullptr;
  if (options.handoff_taps || options.satlegalize_route_vias || (options.pg != "none" && options.pg != "off")) {
    tech_profile = &placement_tech_profile(tech, options);
  }
  if (options.handoff_taps && !tech.macros.contains(tech_profile->tap_master)) {
    throw std::invalid_argument("handoff taps require the " + tech_profile->name + " tap master in the LEF: " + tech_profile->tap_master);
  }
  if (!options.pg_channels.empty() && (options.pg == "none" || options.pg == "off")) {
    throw std::invalid_argument("PG channel patches require an enabled native power grid");
  }
  if (options.pg_channel_max_ir_drop_v && (!std::isfinite(*options.pg_channel_max_ir_drop_v) || *options.pg_channel_max_ir_drop_v < 0)) {
    throw std::invalid_argument("PG channel IR-drop limit must be finite and nonnegative (volts)");
  }
  std::optional<Pg_profile> pg_profile;
  if (options.pg != "none" && options.pg != "off") {
    if (!options.handoff_taps) {
      throw std::invalid_argument("synth.place.pg requires synth.place.handoff.taps=true");
    }
    pg_profile = options.tuned_pg ? *options.tuned_pg : power_grid_profile(*tech_profile);
    pg_profile->channels = options.pg_channels;
    pg_profile->channel_max_ir_drop_v = options.pg_channel_max_ir_drop_v;
    pg_profile->tolerate_macro_pin_overlap = options.pg_tolerate_macro_pin_overlap;
  }
  const bool seed_macro = options.completed_stage == Placement_stage::macro && options.full && !options.timing_seed && !options.retain_placement
                          && !options.cell_stage && !options.previous && options.chunk_manifest.empty()
                          && (options.macro_seed != "free" || options.macro_replay_poses);
  const bool chunk_stage = options.fp_chunks && !options.fp_place && options.full && !options.previous && !options.retain_placement && !options.timing_seed
                           && !options.cell_stage && !options.metadata_finalized && !macro_active;
  if (!options.chunk_manifest.empty() && !chunk_stage) {
    throw std::invalid_argument("chunk export requires the initial chunk floorplan; restart or macro-only placement cannot produce independent homes");
  }
  const bool has_hints = options.metadata && !options.metadata->select("livehd.placement.hints", source.get_name()).empty();
  if (macro_active && has_hints) {
    livehd::diag::warn("pass.place", "placement-hint-mode", "unsupported")
        .msg("placement metadata hints are supported by native FP/macro GP, not the experimental h2d solver; hints ignored")
        .emit();
  }
  const auto hint_scopes
      = (chunk_stage || has_hints || options.gui) && !macro_active && !options.timing_seed && !options.retain_placement && !options.metadata_finalized
            ? (options.metadata_scopes ? *options.metadata_scopes : placement_hint_scopes(source, tech))
            : std::vector<Hint_scope>{};
  const std::string hint_design(source.get_name());
  std::optional<Placement_hints> placement_hints;
  const auto centroid_stage = std::make_shared<Centroid_stage>();
  std::optional<Macro_hierarchy> hierarchy;
  if (macro_active) {
    hierarchy = macro_hierarchy(source, tech, options.liberty);
  }

  std::unordered_set<hhds::Gid> preserved;
  for (const auto& g : source.definitions().graphs()) {
    if (tech.macros.contains(std::string(g->get_name()))) {
      preserved.insert(g->get_gid());
    }
  }
  Result result;
  // The flat netlist takes the source name in the caller's library. Every
  // placement owns a fresh library; a reused one would keep the stale name.
  if (library.find_io(source.get_name())) {
    throw std::invalid_argument(std::format("placement library already holds '{}': each placement needs its own library", source.get_name()));
  }
  result.graph = partition::flatten_hierarchy(&source, &library, source.get_name(), nullptr, false, preserved, {}, true);
  if (!result.graph) {
    throw std::runtime_error("cannot flatten mapped netlist for placement");
  }
  auto& graph = *result.graph;
  if (release_source) {
    release_source();  // Nothing below this point may read source or its library.
  }
  remove_transparent_latches(graph);
  if (!options.fixed_output_names.empty()) {
    restore_fixed_output_names(graph, options.fixed_output_names);
  }
  if (options.floorplan.empty()) {
    disambiguate_physical_instances(graph);
  }
  View v;
  v.set_chunk_plan(options.accepted_chunk_plan);
  auto weight_roles = options.library_roles();
  if ((options.clock_leaf_pull > 0 || options.clock_gate_pull > 0) && !options.fp_place) {
    v.anchor_technology = options.technology_cache;  // the discrete gate forks (v.discrete_gate_nets) of the leaf and gate pulls
  }
  if (!options.timing_seed && !options.retain_placement) {
    v.calibration = options.calibration;
    if (v.calibration && options.generated_core && options.completed_stage == Placement_stage::macro) {
      v.macro_reserve = v.calibration->macro_reserve(options.utilization);
    }
  }
  v.cohesion_pull = options.cohesion;
  v.clock_tree_nets = options.clock_tree_nets;
  v.mapped_clock_leaf_fanout = options.clock_tree && options.clock_tree_nets ? options.clock_leaf_fanout : 0;
  weight_roles.reset_is_data = pcrs_active(options);
  v.prects = weight_roles;
  v.native_orientations = macro_active;
  // ECO starts from the supplied physical frame; centroid initialization is a
  // fresh-placement stage and must not overwrite its unchanged neighbors.
  v.centroids = !options.previous && !options.timing_seed && options.fp_place;
  v.color_centroids = v.centroids && options.fp_place && options.fp_colors;
  v.placement_colors = v.color_centroids && options.fp_color_source != "synthesis";
  v.memory_colors = options.fp_color_source == "memory_first";
  v.color_maximum = options.fp_color_maximum;
  v.color_minimum = options.fp_color_minimum < 0 ? options.fp_minimum : options.fp_color_minimum;
  if (v.placement_colors) {
    if (options.liberty.empty()) {
      throw std::invalid_argument("placement colors require Liberty pin-role metadata");
    }
    v.fp_ports = floorplan_ports(options.technology().cells);
  }
  v.centroid_minimum = options.fp_minimum;
  v.centroid_min_copies = options.fp_min_copies;
  v.centroid_min_macros = options.fp_min_macros;
  v.hierarchy_snap = options.macro_snap;
  v.wished_rows = options.route_handoff || options.wished;
  v.align_macros = options.macro_align_weight > 0 || options.macro_snap;
  v.global_macro_alignment = options.macro_align_global && options.macro_align_weight > 0;
  v.weights = options.net_weights;
  v.crossing_pins = options.crossing_pins;
  v.crossing_weight = std::midpoint(1., options.timing_max_weight);
  v.fp.design = std::string(graph.get_name());
  v.fp.dbu = tech.dbu;
  const auto memories = memory_proxies(graph, tech, options.liberty, options.legroute_options.route_layers);
  Resolver resolver(tech, memories, options.unknown_const_zero);
  collect_control_roles(graph, resolver, v.prects);
  result.prects = v.prects;
  // The flat reset nets are bounded before the first cell is read. The tree's
  // nets keep their wirelength edges (make_arrays), so the buffers sit near
  // their loads, while the reset stays out of repair and criticality.
  // A driver that resolves to a constant (the tied inactive pin of a clear+preset flop) is not a reset net.
  const auto reset_constant = [&](const Pin& driver) {
    try {
      return resolver.bit(driver, 0).constant >= 0;
    } catch (const std::exception&) {
      return true;  // unknown constant: left to the tie logic
    }
  };
  const bool use_pcrs = pcrs_in_placement(options);
  pcrs::Stats pcrs_stats;
  bool missing_wire_rc = false;
  if (options.allow_missing_wire_rc && !options.timing_seed && !options.fp_evaluate && !options.gp_rank && !options.gui_rank && !options.native_gp_timing
      && !options.after_stage && !options.gp_observer) {
    try {
      (void)options.signal_wire(tech);
    } catch (const std::runtime_error& e) {
      if (std::string_view(e.what()) != "technology has no characterized signal or horizontal/vertical wire RC; supply synth.wire_rc") {
        throw;
      }
      missing_wire_rc = true;
    }
  }
  if (use_pcrs) {
    // The tree's cells are sized by pcrs for the pins and the wire they drive (positions are in DBU).
    const auto reset_wire = missing_wire_rc ? Wire_rc{} : options.signal_wire(tech);
    pcrs_stats = pcrs::distribute_resets(graph, tech, options.technology().cells,
                                         {.fanout = options.reset_fanout,
                                          .depth = options.pcrs_depth.get(),
                                          .seed = options.previous ? options.previous.get() : options.restart_seed.get(),
                                          .no_gp = options.iterations == 0,
                                          .wire_ff_per_unit = std::max(reset_wire.horizontal_c, reset_wire.vertical_c) / tech.dbu,
                                          .route_layers = options.legroute_options.route_layers,
                                          .models = options.technology().clock_library().get()});
    result.pcrs_stats = std::make_shared<const pcrs::Stats>(pcrs_stats);
  }
  const auto reset_tree
      = !options.reset_after_gr && !options.mutation_policy().no_buffer_edits && options.reset_fanout && !use_pcrs
            ? buffer_reset_nets(graph, tech, options.technology().cells, options.reset_fanout, reset_constant, options.legroute_options.route_layers)
            : Reset_tree_stats{};
  const auto port_buffers = !options.mutation_policy().no_buffer_edits
                                ? buffer_port_feedthroughs(graph, tech, options.technology().cells, options.legroute_options.route_layers)
                                : Reset_tree_stats{};
  if (const auto minted = std::max(reset_tree.buffer_um2, port_buffers.buffer_um2); options.growth_budget && minted > 0) {
    // Both trees mint the smallest buffer: only an upsize above it is growth.
    options.growth_budget->tree_master_um2 = minted;
  }
  double area = 0;
  int64_t max_width = 0, max_height = 0;
  std::string site_name;
  // The plan knows a group of cells by its name. A cell without a color that the flow has added since then, a clock buffer for
  // example, must not get the name of such a group: it would have to go to the home of the group.
  const bool after_plan = v.partitioned() && gu::Placement_block::table_of(&graph) != nullptr;
  gu::Placement_block::Writer placement_blocks(&graph);  // for this loop only: flushed right after it
  for (auto node : graph.body().nodes()) {
    if (auto io = node.get_subnode_io(); io || memories.contains(node.get_debug_nid())) {
      const auto name = io ? std::string(io->get_name()) : memories.at(node.get_debug_nid());
      auto it = tech.macros.find(name);
      if (it == tech.macros.end()) {
        throw std::runtime_error("mapped cell/macro absent from LEF: " + name);
      }
      const auto& macro = it->second;
      if (!macro.has_size) {
        throw std::runtime_error("placed LEF macro has no SIZE: " + name);
      }
      if (macro.site != site_name && !macro.site.empty() && macro.klass.starts_with("CORE") && !tech.sites.contains(macro.site)) {
        throw std::invalid_argument(std::format("master {} requires missing LEF SITE {}", name, macro.site));
      }
      include_core_site(tech, macro, site_name);
      auto instance = std::string(node.get_name());
      if (instance.empty()) {
        throw std::runtime_error("mapped physical cell has no stable instance name");
      }
      Ann_place p(0, 0, macro.width * tech.dbu, macro.height * tech.dbu);
      if (auto attr = node.attr(attrs::place); attr.has()) {
        p.x = attr.get().x;
        p.y = attr.get().y;
        p.status = attr.get().status;
        p.orientation = attr.get().orientation;
        // The timing-seed placement before this one packed the memory proxies and saved them FIXED. The floorplan stage plans
        // movable macros only (it ignores fixed ones), so it starts them from that packing but lets them move.
        if (v.centroids && !io && memories.contains(node.get_debug_nid())) {
          p.status = Status::PLACED;
        }
      }
      if (p.width <= 0 || p.height <= 0) {
        throw std::runtime_error("invalid LEF cell size: " + name);
      }
      const auto dot = instance.rfind('.');
      const auto prefix = dot == std::string::npos ? std::string{} : instance.substr(0, dot);
      // A cell keeps the block it already has; a new one gets its instance prefix and color. The node holds an
      // id and the graph each block text once (graph/shared_text.hpp).
      auto block_id = gu::Placement_block::id_of(node);
      if (block_id == 0 && !(after_plan && gu::node_color_of(node) == 0)) {
        block_id = placement_blocks.id(std::format("{}:{}", prefix, gu::node_color_of(node)));
        placement_blocks.set(node, block_id);
      }
      const auto block = placement_blocks.text(block_id);
      if (options.learn && !options.learn->started && ph::hard_macro(macro)) {
        options.learn->macro_colors[instance] = gu::Color_group::has(node) ? std::string(gu::Color_group::text(node)) : std::string(block);
      }
      if (v.calibration) {
        v.calibration->owners[instance] = gu::Color_group::has(node) ? std::string(gu::Color_group::text(node)) : std::string(block);
      }
      if (options.cohesion > 0 || v.align_macros) {
        if (gu::Color_group::has(node)) {
          v.cohesion_owners.emplace(instance, gu::Color_group::text(node));
        }
      }
      v.cells.push_back({node, instance, name, block, p});
      area += double(p.width) * p.height;
      max_width = std::max(max_width, p.width);
      max_height = std::max(max_height, p.height);
    } else if (!Ntype::is_pin_trackable(gu::type_op_of(node)) && gu::type_op_of(node) != Ntype_op::AttrSet) {
      throw std::runtime_error("unmapped physical object: " + std::string(Ntype::get_name(gu::type_op_of(node))));
    }
  }
  placement_blocks.flush();
  if (v.cells.empty()) {
    throw std::runtime_error("placement needs at least one mapped physical cell");
  }
  if (v.calibration && !v.calibration->roomy.empty()) {
    auto missing = v.calibration->roomy;
    for (const auto& [cell, color] : v.calibration->owners) {
      missing.erase(color);
    }
    if (!missing.empty()) {
      diag::warn("pass.place", "place-spread", "name")
          .msg("synth.place.spread: no cell has the color {}", absl::StrJoin(missing, " or "))
          .hint("the colors change with the netlist and with the size of the core")
          .emit();
    }
  }
  std::optional<ph::Floorplan> imported_frame;
  const auto* worker_supply = options.chunk_frame && !options.chunk_frame->supply.special_nets.empty() ? &options.chunk_frame->supply : nullptr;
  if (!options.floorplan.empty()) {
    const auto* known = options.previous ? options.previous.get() : options.restart_seed.get();
    imported_frame = options.chunk_frame ? options.chunk_frame->read(options.floorplan, known) : ph::read_def(options.floorplan, known);
    Def_name_binding cells, ports;
    const auto is_block = [&](const std::string& master) {
      const auto m = tech.macros.find(master);
      return m != tech.macros.end() && m->second.klass.starts_with("BLOCK");
    };
    for (const auto& cell : v.cells) {
      cells.add(cell.name);
      if (is_block(cell.macro)) {
        cells.add_folded(cell.name);
      }
    }
    const auto io = graph.get_io();
    const auto add_ports = [&](const auto& declarations) {
      for (const auto& d : declarations) {
        for (int b = 0; b < std::max(1, static_cast<int>(d.bits)); ++b) {
          ports.add(bit_name(d.name, std::max(1, static_cast<int>(d.bits)), b));
        }
      }
    };
    add_ports(io->get_input_pin_decls());
    add_ports(io->get_output_pin_decls());
    std::unordered_map<Name, Name> bound;  // component by its spelling in the file, which the nets use too
    for (auto& component : imported_frame->components) {
      const bool block = is_block(component.macro);
      const auto name = block ? cells.resolve_folded(component.name) : cells.resolve(component.name);
      if (block) {
        if (!v.external_macro_names.emplace(name, component.name).second) {
          throw std::invalid_argument("multiple imported macro components bind to " + name);
        }
      }
      bound.emplace(component.name, name);
      component.name = name;
    }
    for (auto& blockage : imported_frame->blockages) {  // a halo names its macro: follow the component's new spelling
      if (!blockage.component.empty()) {
        blockage.component = cells.resolve_folded(blockage.component);
      }
    }
    for (auto& terminal : imported_frame->terminals) {
      terminal.name = ports.resolve(terminal.name);
    }
    for (auto& net : imported_frame->nets) {
      for (auto& connection : net.connections) {
        if (connection.instance == "PIN") {
          connection.pin = ports.resolve(connection.pin);
        } else {
          const auto found = bound.find(connection.instance);
          connection.instance = found != bound.end() ? found->second : Name(cells.resolve(connection.instance));
        }
      }
    }
  }
  const auto* input_frame = imported_frame ? &*imported_frame : options.previous.get();
  if (input_frame && !input_frame->rows.empty()) {
    site_name = input_frame->rows.front().site;
  }
  if (site_name.empty() && !tech.sites.empty()) {
    site_name = tech.sites.begin()->first;
  }
  if (site_name.empty() || !tech.sites.contains(site_name)) {
    throw std::runtime_error("mapped cells have no LEF SITE");
  }
  const auto& site = tech.sites.at(site_name);
  const int64_t sw = std::llround(site.width * tech.dbu), rh = std::llround(site.height * tech.dbu);
  if (sw <= 0 || rh <= 0) {
    throw std::runtime_error("invalid LEF SITE dimensions");
  }
  if (automatic_options) {
    resolve_macro_halo_in_place(*automatic_options, site.height);
  }
  const auto [cell_halo_x, cell_halo_y] = effective_halo(options);
  const auto bus_endpoint = [&](Pin pin, int bit) {
    const auto endpoint = resolver.bit(pin, bit);
    if (options.boundarypins.enabled) {
      if (const auto name = pin.attr(attrs::pin_name); name.has()) {
        if (gu::bits_of(pin) > 1) {
          v.bus_names.try_emplace(endpoint, Bus_bit{std::string(name.get()), bit});
        } else if (const auto identity = indexed_bus_bit(std::string(name.get()))) {
          v.bus_names.try_emplace(endpoint, *identity);
        }
      }
    }
    return endpoint;
  };
  // Build physical connectivity before sizing the frame: replicated ties are
  // real cells and must consume capacity from the first placement iteration.
  std::set<std::pair<std::string, std::string>> unresolved_pins;
  if (options.unresolved_def_nets) {
    for (const auto& net : *options.unresolved_def_nets) {
      if (net.connections.empty()) {
        continue;
      }
      const auto& first = net.connections.front();
      Endpoint key{first.instance, first.pin, -1};
      v.undirected_edges.insert(key);
      auto& pins = v.nets[key];
      for (const auto& pin : net.connections) {
        unresolved_pins.emplace(pin.instance, pin.pin);
        if (&pin != &first) {
          pins.push_back({pin.instance, pin.pin, -1});
        }
      }
    }
  }
  for (const auto& decl : graph.get_io()->get_output_pin_decls()) {
    if (unresolved_pins.contains({"PIN", decl.name})) {
      continue;
    }
    const auto drivers = graph.get_output_pin(decl.name).get_driver_pins();
    if (drivers.size() != 1) {
      throw std::runtime_error("top output needs exactly one driver: " + decl.name);
    }
    for (int bit = 0; bit < std::max(1, int(decl.bits)); ++bit) {
      v.nets[bus_endpoint(drivers.front(), bit)].push_back({"PIN", bit_name(decl.name, std::max(1, int(decl.bits)), bit), -1});
    }
  }
  for (const auto& cell : v.cells) {
    const bool memory = memories.contains(cell.node.get_debug_nid());
    for (auto sink : cell.node.inp_sorted_pins()) {
      if (memory && !state_proxy_input(cell.node, sink.get_port_id())) {
        continue;
      }
      if (options.unresolved_def_nets && unresolved_pins.contains({cell.name.str(), pin_name(sink)})) {
        continue;
      }
      const auto drivers = sink.get_driver_pins();
      if (drivers.size() != 1) {
        throw std::runtime_error("physical input needs exactly one driver: " + cell.name);
      }
      if (memory) {
        for (int b = 0; b < std::max(1, gu::bits_of(drivers.front())); ++b) {
          v.nets[bus_endpoint(drivers.front(), b)].push_back({cell.name, memory_pin(sink.get_port_id(), b, false), -1});
        }
        continue;
      }
      const auto& macro = tech.macros.at(cell.macro);
      const auto name = pin_name(sink);
      if (macro.pins.contains(name)) {
        v.nets[bus_endpoint(drivers.front(), 0)].push_back({cell.name, name, -1});
      } else {
        bool found = false;
        for (int b = 0; macro.pins.contains(std::format("{}[{}]", name, b)); ++b) {
          v.nets[bus_endpoint(drivers.front(), b)].push_back({cell.name, std::format("{}[{}]", name, b), -1});
          found = true;
        }
        if (!found) {
          std::string declared;
          if (auto cell_io = cell.node.get_subnode_io()) {
            for (const auto& d : cell_io->get_input_pin_decls()) {
              declared += std::format(" in {}={}", d.name, d.port_id);
            }
            for (const auto& d : cell_io->get_output_pin_decls()) {
              declared += std::format(" out {}={}", d.name, d.port_id);
            }
          }
          throw std::runtime_error(std::format("physical input pin absent from LEF: {}/{} (instance {}, sink port {}, declared{})", cell.macro, name, cell.name,
                                               sink.get_port_id(), declared));
        }
      }
    }
  }
  struct Imported_tie {
    bool value;
    size_t cell;
  };
  std::map<Endpoint, Imported_tie> characterized_ties;
  std::map<std::pair<std::string, std::string>, size_t> tie_limits;  // the loads that Liberty allows an output of a tie cell
  if (!options.liberty.empty()) {
    for (const auto& model : options.technology().cells.constants) {
      v.constant_masters.insert(model.name);
      for (size_t i = 0; i < v.cells.size(); ++i) {
        if (v.cells[i].macro == model.name) {
          for (const auto& [pin, value] : model.outputs) {
            characterized_ties.emplace(Endpoint{v.cells[i].name, pin, -1}, Imported_tie{value, i});
          }
        }
      }
    }
    for (const auto& drive : options.technology().cells.drives) {
      if (drive.max_fanout && v.constant_masters.contains(drive.name)) {
        tie_limits.emplace(std::pair(drive.name, drive.output), size_t(std::max(1., *drive.max_fanout)));
      }
    }
  }
  std::array<std::optional<Tie_cell>, 2> tie_cells;
  if (v.nets.contains(Endpoint{{}, {}, 0}) || v.nets.contains(Endpoint{{}, {}, 1})) {
    tie_cells = find_tie_cells(options, tech, site_name);
  }
  // Index the mapped cells once for constant inputs and matching a supplied frame.
  // Owning names and vector indices stay valid when tie cells grow v.cells;
  // make_arrays rebuilds this same index after sorting the completed cells.
  if (input_frame || tie_cells[0] || tie_cells[1] || !characterized_ties.empty()) {
    for (size_t i = 0; i < v.cells.size(); ++i) {
      v.cell.try_emplace(v.cells[i].name, i);
    }
  }
  const auto standard_user = [&](const Endpoint& sink) -> const Cell* {
    const auto user = v.cell.find(sink.instance);
    return user != v.cell.end() && tech.macros.at(v.cells[user->second].macro).klass.starts_with("CORE") ? &v.cells[user->second] : nullptr;
  };
  const auto waits = [&](const Endpoint& sink) { return options.cell_constants == Cell_constants::logical && standard_user(sink); };
  const auto tie_fanout = [&](const std::string& master, const std::string& output) {
    const size_t most = options.virtual_buffer_fanout ? std::min(16U, options.virtual_buffer_fanout) : 16;
    const auto limit = tie_limits.find({master, output});
    return limit == tie_limits.end() ? most : std::min(most, limit->second);
  };
  // Constant inputs side by side share a tie cell: those of one macro, and those of standard cells that have their places. With one cell
  // for each, the hundreds of unused inputs of a large macro send as many wires through the few tracks beside it, and their cells find no
  // room there. A design whose flops all have a set input that few of them use would have as many tie cells as flops.
  const auto tie_groups = [&](const std::vector<Endpoint>& sinks, const std::string& master, const std::string& output) {
    std::vector<Constant_input> inputs(sinks.size());
    for (size_t i = 0; i < sinks.size(); ++i) {
      const auto user = v.cell.find(sinks[i].instance);
      const auto* standard = standard_user(sinks[i]);
      if (user == v.cell.end() || (standard && options.cell_constants != Cell_constants::shared)) {
        inputs[i].placed = false;
        continue;
      }
      const auto& macro = tech.macros.at(v.cells[user->second].macro);
      const auto [x, y] = placement_pin_offset(macro, sinks[i].pin, standard ? standard->place.orientation : Orientation::N, tech.dbu);
      inputs[i]
          = standard ? Constant_input{{}, standard->place.x + x, standard->place.y + y, sinks[i].pin} : Constant_input{sinks[i].instance, x, y, sinks[i].pin};
    }
    return share_tie_cells(inputs, 20 * tech.sites.at(site_name).height * tech.dbu, tie_fanout(master, output));
  };
  for (const auto& [driver, sinks] : v.nets) {
    if (driver.constant >= 0) {
      const auto& selected = tie_cells[driver.constant];
      if (!selected) {
        if (options.ignore_tie) {
          continue;  // left as a logical constant: no tie area
        }
        throw std::runtime_error(
            std::format("no usable Liberty/LEF constant-{} driver. Provide matching synth.liberty and synth.lef cells "
                        "or set synth.place.debug_allow_no_tie_cell=true for estimates only",
                        driver.constant));
      }
      const auto& master = tech.macros.at(selected->cell.name);
      std::vector<Endpoint> now;
      std::ranges::copy_if(sinks, std::back_inserter(now), std::not_fn(waits));
      // The cells that come later need room as well. A group is about half full: its square seldom holds a multiple of the limit.
      const double later = 2. * double(sinks.size() - now.size()) / double(tie_fanout(selected->cell.name, selected->output));
      area += (double(tie_groups(now, selected->cell.name, selected->output).size()) + later) * selected->area * tech.dbu * tech.dbu;
      max_width = std::max(max_width, int64_t(std::llround(master.width * tech.dbu)));
      max_height = std::max(max_height, int64_t(std::llround(master.height * tech.dbu)));
    } else if (const auto tie = characterized_ties.find(driver); !options.preserve_imported_ties && tie != characterized_ties.end() && sinks.size() > 1) {
      const auto& cell = v.cells[tie->second.cell];
      area += (tie_groups(sinks, cell.macro, driver.pin).size() - 1) * double(cell.place.width) * cell.place.height;
    }
  }
  v.macro_halos = options.legroute_options.macro_halos;
  v.halo_x = macro_halo(cell_halo_x, tech.dbu, sw);
  v.halo_y = macro_halo(cell_halo_y, tech.dbu, rh);
  {
    std::set<std::string> masters;
    for (const auto& c : v.cells) {
      masters.insert(c.macro);
    }
    // Macro spacing never takes the final-cell halo override: macro-to-macro clearance keeps the macro halo.
    v.pdn_rules = macro_pdn_rules(tech, masters, options);
    const auto metal = macro_metal_channel(tech, masters, options);
    const auto levels = !v.pdn_rules || options.macro_pdn == "off" ? std::vector{Pg_macro_level::off}
                        : options.macro_pdn == "auto"              ? std::vector{Pg_macro_level::gap, Pg_macro_level::align, Pg_macro_level::off}
                                                                   : std::vector{requested_pdn_level(options)};
    v.pdn_ladder.clear();
    // macro.row_strip: a handoff that cuts rows tap_row_halo around each macro leaves channel - 2 x halo of row in a
    // macro-to-macro channel; keep that strip at least row_strip wide on both axes (strongest levels first), and
    // fall back to the plain channels when the macros cannot fit with it.
    int64_t row_floor_x = 0, row_floor_y = 0;
    if (options.macro_row_strip != 0) {
      const ph::Tech_profile* profile = nullptr;
      try {
        profile = &placement_tech_profile(tech, options);
      } catch (const std::invalid_argument&) {
        profile = nullptr;  // an unregistered technology: no known handoff row cut
      }
      if (profile && profile->tap_row_halo > 0) {
        // across the rows (x) the strip must hold a buffer's width; along them (y) enough rows for the buffers the
        // pins on both macro faces need (ORFS hold/repair buffers pile up in a 5-row channel)
        const auto halo = 2 * std::llround(profile->tap_row_halo * tech.dbu);
        const auto strip
            = [&](int64_t placement_halo) { return options.macro_row_strip < 0 ? 2 * placement_halo : channel_dbu(options.macro_row_strip, tech); };
        row_floor_x = halo + strip(v.halo_x);
        row_floor_y = halo + strip(v.halo_y);
      }
    }
    // A pinned macro face against the core edge needs the same usable strip as a channel: half a channel there
    // left vortex's hold buffers 2.7 um of row (DPL-0036 on 359 of them).
    v.pin_edge_x = row_floor_x;
    v.pin_edge_y = row_floor_y;
    // In a macro array the gaps carry the through traffic as well as the
    // pin escapes. Try a padded gcell on each facing edge before reverting
    // to the ordinary spacing levels. The outside edge has no facing bank.
    if (options.chunk_frames && options.chunk_learn_work > 0 && options.generated_core && options.area_search && options.growth_budget && !options.macro_channel
        && options.macro_row_strip < 0 && options.growth_budget->baseline.macro_um2 > 3 * options.growth_budget->baseline.area_um2
        && std::ranges::count_if(v.cells, [&](const Cell& c) { return ph::hard_macro(tech.macros.at(c.macro)); }) > 1) {
      int64_t flop_width = 0;
      for (const auto& name : masters) {
        const auto& m = tech.macros.at(name);
        if (m.klass.starts_with("CORE") && std::llround(m.height * tech.dbu) == rh
            && std::ranges::any_of(m.pins, [](const auto& pin) { return pin.second.use == "CLOCK"; })) {
          flop_width = std::max<int64_t>(flop_width, std::llround(m.width * tech.dbu));
        }
      }
      if (flop_width > 0) {
        const auto padded = flop_width + 2 * sw * options.terminal_legalize_options.padding_sites;
        const auto corridor = 2 * options.legroute_options.tile_flops * padded;
        row_floor_x = std::max<int64_t>(row_floor_x, corridor);
        row_floor_y = std::max<int64_t>(row_floor_y, corridor);
      }
    }
    const auto add_level = [&](Pg_macro_level level, int64_t x, int64_t y) {
      if (v.pdn_ladder.empty() || v.pdn_ladder.back().channel_x != x || v.pdn_ladder.back().channel_y != y) {
        v.pdn_ladder.push_back({level, x, y});
      }
    };
    for (const int pass : {0, 1}) {
      if (pass == 1 && row_floor_x == 0 && row_floor_y == 0) {
        break;
      }
      for (const auto level : levels) {
        const auto [x, y] = macro_channel_at(tech, metal, v.pdn_rules, level);
        add_level(level, pass == 0 ? std::max(x, row_floor_x) : x, pass == 0 ? std::max(y, row_floor_y) : y);
      }
    }
    v.pdn_attempts.clear();
    v.pdn_selected = false;
    set_pdn_level(v, 0);
    if (options.macro_pdn_origin) {
      v.pdn_origin
          = std::array<int64_t, 2>{std::llround(options.macro_pdn_origin->first * tech.dbu), std::llround(options.macro_pdn_origin->second * tech.dbu)};
    }
  }
  v.sliver_snap = options.macro_slivers;
  if (options.macro_edge_snap) {
    // Explicit microns now; auto (-1) resolves against the placement core when the snap runs.
    v.edge_snap_x = options.macro_edge_snap->first < 0 ? -1 : channel_dbu(options.macro_edge_snap->first, tech);
    v.edge_snap_y = options.macro_edge_snap->second < 0 ? -1 : channel_dbu(options.macro_edge_snap->second, tech);
  }
  // Padded macro occupancy: each side reserves the halo, or half the channel when that is larger.
  const auto pad_x = std::max(v.halo_x, (v.channel_x + 1) / 2);
  const auto pad_y = std::max(v.halo_y, (v.channel_y + 1) / 2);
  // The density target scales the requested clearance. Rounding it up to
  // a site and a row is a packing constraint, charged in the fit bound.
  const auto clearance_x = std::max(macro_halo(cell_halo_x, tech.dbu, 1), (v.channel_x + 1) / 2);
  const auto clearance_y = std::max(macro_halo(cell_halo_y, tech.dbu, 1), (v.channel_y + 1) / 2);
  double padded_macros = 0, requested_macros = 0;
  double macro_area = 0;  // hard macros, unpadded
  // A fixed core must hold every macro with the weakest channel macro.pdn may use (auto degrades); a generated core
  // is sized for the requested one.
  const auto must_pad_x = std::max(v.halo_x, (v.pdn_ladder.back().channel_x + 1) / 2);
  const auto must_pad_y = std::max(v.halo_y, (v.pdn_ladder.back().channel_y + 1) / 2);
  auto must_width = max_width, must_height = max_height;
  int64_t cell_width = 0, cell_height = 0, padded_width = 0, padded_height = 0;
  for (const auto& c : v.cells) {
    if (ph::hard_macro(tech.macros.at(c.macro))) {
      must_width = std::max(must_width, c.place.width + 2 * must_pad_x);
      must_height = std::max(must_height, c.place.height + 2 * must_pad_y);
      padded_width = std::max(padded_width, c.place.width + 2 * pad_x);
      padded_height = std::max(padded_height, c.place.height + 2 * pad_y);
      // The partitioner reserves complete sites and rows around the
      // halo. Budget the same slots when generating the worker frame.
      if (options.chunk_adaptive_aspect && (pad_x || pad_y)) {
        padded_macros += double((c.place.width + 2 * pad_x + sw - 1) / sw * sw) * ((c.place.height + 2 * pad_y + rh - 1) / rh * rh);
      } else {
        padded_macros += double(c.place.width + 2 * pad_x) * (c.place.height + 2 * pad_y);
      }
      requested_macros += double(c.place.width + 2 * clearance_x) * (c.place.height + 2 * clearance_y);
      macro_area += double(c.place.width) * c.place.height;
    } else {
      cell_width = std::max(cell_width, c.place.width);
      cell_height = std::max(cell_height, c.place.height);
    }
  }
  max_width = std::max(max_width, padded_width);
  max_height = std::max(max_height, padded_height);
  auto env = environment_key(options, tech);
  if (options.area_search && padded_macros > 0) {
    env += ":macro-core-v2";
  }
  if (options.cohesion > 0 || v.align_macros) {
    uint64_t membership = hash_util::kFnv1a64_offset;
    for (const auto& [name, group] : v.cohesion_owners) {
      membership = hash_text(name, membership);
      membership = hash_text(group, membership);
    }
    env += std::format(":groups:{:016x}", membership);
  }
  if (options.fp_chunks && !options.fp_place) {
    // A cache hit locks cell positions before plan_color_chunks builds the new fences.
    // A different partition or interface needs a fresh placement even if every cell is unchanged.
    env += std::format(":chunks8:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}", options.chunk_memory_bytes, options.explicit_chunk_gate, options.chunk_seed_detail,
                       options.chunk_target, options.chunk_repeated_scopes, options.chunk_pack_scopes, options.chunk_shape_rank, options.chunk_area_weight,
                       options.chunk_connectivity, options.chunk_learn_trials, options.chunk_route_layers.size(), options.chunk_route_layers,
                       options.chunk_auto_scopes, options.chunk_adaptive_aspect);
    if (options.chunk_adaptive_aspect) {
      env += std::format(":color-tiling-v2:{}", Chunk_shape::adaptive_max_aspect);
    }
    if (options.chunk_frames) {
      env += std::format(":worker-frames:{}:{}", options.chunk_learn_work, options.chunk_learn_density);
    }
    if (options.chunk_seed_cache != "off") {
      env += ":seedcache:" + options.chunk_seed_cache;  // the seeds change with it; the default keeps the old identity
    }
    if (options.metadata) {
      for (const char* cls : {chunk_guidance_class, chunk_plan_class}) {
        for (const auto* record : options.metadata->select(cls, hint_design)) {
          env += std::format(":{:016x}", hash_text(metadata::canonical(*record)));
        }
      }
    }
  }
  const auto cache_path = (options.timing_seed || options.retain_placement || options.restart_seed || options.learned_seed || options.handoff_taps
                           || options.cache_dir.empty() || (chunk_stage && options.gui) || has_hints || options.fixed_macro_poses || seed_macro)
                              ? std::string{}
                              : options.cache_dir + "/placement.json";
  auto previous = options.previous;
  bool cached_reference = false;
  if (!previous && options.floorplan.empty() && !cache_path.empty() && fs::is_regular_file(cache_path)
      && fs::is_regular_file(options.cache_dir + "/floorplan.def")) {
    rapidjson::Document cached;
    cached.Parse(file_text(cache_path).c_str());
    if (!cached.HasParseError() && cached.IsObject() && cached.HasMember("environment") && cached["environment"].IsString()
        && cached["environment"].GetString() == env) {
      try {
        auto frame = ph::read_def(options.cache_dir + "/floorplan.def");
        auto solver = frame;
        prepare_rows(tech, solver);
        for (auto& c : frame.components) {
          const auto master = tech.macros.find(c.macro);
          if (master != tech.macros.end()) {
            c.place.width = std::llround(master->second.width * tech.dbu);
            c.place.height = std::llround(master->second.height * tech.dbu);
          }
        }
        const auto width = solver.rows.front().count * sw, height = static_cast<int64_t>(solver.rows.size()) * rh;
        if (frame.design == graph.get_name() && area <= double(width) * height && max_width <= width && max_height <= static_cast<int64_t>(height)) {
          previous = std::make_shared<ph::Floorplan>(std::move(frame));
          cached_reference = true;
        }
      } catch (const std::exception&) { /* A stale frame never blocks a fresh placement. */
      }
    }
  }
  // Rows this run may still regenerate: fresh ones, or a private cached frame
  // (a cache must never make a placement fail that a cold run would accept).
  // Keep a separate contiguous band per site. A site's name carries physical rules
  // even when several sites share one lattice. Reserve complete stacks for the
  // tallest masters, and enough columns for all instances at the requested density.
  struct Site_demand {
    int64_t span = 1, sites = 0;
    bool flip = true;
    std::string master;
  };
  std::map<std::string, Site_demand> site_demand;
  std::set<std::string> required_masters;
  for (const auto& c : v.cells) {
    const auto& m = tech.macros.at(c.macro);
    if (!m.klass.starts_with("CORE") || m.site.empty()) {
      continue;
    }
    // Sub-row objects may be left as wished positions for the router. They
    // cannot be anchored by the native row solver.
    if (options.route_handoff && c.place.height < rh) {
      continue;
    }
    const auto& row_site = ph::placement_site(tech, m, site_name);
    const auto& declared = tech.sites.at(m.site);
    const auto width = std::llround(declared.width * tech.dbu), height = std::llround(declared.height * tech.dbu);
    if (options.floorplan.empty() && !options.previous
        && ((row_site != site_name && (width != sw || height != rh)) || c.place.width % sw || c.place.height % rh)) {
      throw std::invalid_argument(
          std::format("master {} requires site {} ({} x {} DBU) for size {} x {} DBU, incompatible with available {} rows ({} x {} DBU)", c.macro, m.site,
                      width, height, c.place.width, c.place.height, site_name, sw, rh));
    }
    auto& need = site_demand[row_site];
    if (need.master.empty() || c.place.height / rh > need.span) {
      need.master = c.macro;
      need.span = std::max<int64_t>(1, c.place.height / rh);
    }
    const int64_t padding = c.place.height > rh ? 2 * options.terminal_legalize_options.padding_sites * (width / sw) : 0;
    max_width = std::max<int64_t>(max_width, c.place.width + padding * sw);
    need.sites += (c.place.width / sw + padding) * (c.place.height / rh);
    need.flip &= m.symmetry_x;
    required_masters.emplace(c.macro);
  }
  const auto band_rows = [&](int64_t columns, bool grow) {
    std::map<std::string, int64_t> bands;
    int64_t total = 0;
    for (const auto& [site_id, need] : site_demand) {
      auto count = std::max<int64_t>(need.span, std::ceil(need.sites / (columns * (grow ? options.density : 1.))));
      if (need.flip && count % 2 && site_demand.size() > 1 && grow) {
        ++count;
      }
      bands[site_id] = count;
      total += count;
    }
    return std::pair{bands, total};
  };
  const auto compatible = [&](const ph::Floorplan& frame, bool diagnose) {
    if (frame.rows.empty()) {
      return false;
    }
    const auto controls = anchor_controls(options, options.terminal_legalize_options, first_core_rows(frame));
    for (const auto& master : required_masters) {
      const auto& m = tech.macros.at(master);
      if (has_compatible_rows(tech, frame, master, controls)) {
        continue;
      }
      if (!diagnose) {
        return false;
      }
      std::set<std::string> names;
      std::string available;
      for (const auto& row : frame.rows) {
        if (names.insert(row.site).second) {
          available += " " + row.site;
        }
      }
      std::string pattern;
      if (const auto it = options.multirow_templates.find(master); it != options.multirow_templates.end()) {
        for (const auto access : it->second.half) {
          pattern += access == ph::Row_access::horizontal ? "H" : "V";
        }
      }
      throw std::runtime_error(std::format("master {} requires {} consecutive {} rows with compatible orientation, rails and access {}; available:{}", master,
                                           std::max<size_t>(1, multirow_rows(tech, m, frame)), multirow_site(tech, m, frame), pattern, available));
    }
    return true;
  };
  if (cached_reference && !compatible(*previous, false)) {
    previous.reset();
    cached_reference = false;
  }
  const auto banks = io_banks(tech, options);
  const bool chunk_export = !options.chunk_manifest.empty() && options.snapshots;
  // Standalone and integrated tiling must use the same physical pin
  // centers. Even a sub-track shift changes the global footprint order.
  const bool tile_io = chunk_stage && options.chunk_adaptive_aspect;
  // Both the managed export and a completed multi-home placement may feed
  // independent route workers without an integrated route handoff.
  const bool chunk_handoff = chunk_export || tile_io || (options.fp_chunks && options.chunk_target > 1);
  const auto install_tracks = [&](ph::Floorplan& frame) {
    if (!options.tracks_file.empty()) {
      apply_routing_tracks(tech, frame, file_text(options.tracks_file));
    } else {
      const bool need_grid = options.route_handoff || !options.io_layers.empty() || chunk_handoff;
      for (const auto& layer : apply_default_routing_tracks(tech, frame, need_grid)) {
        const auto& rule = tech.layers.at(layer);
        livehd::diag::warn("pass.place", "row-tracks", "unsupported")
            .msg(
                "the tracks of {} should repeat in every cell row (LEF58_PITCH {} FIRSTLASTPITCH {}), but no row has the height for them; using a uniform grid",
                layer, rule.pitch_y, rule.first_last_pitch)
            .emit();
      }
    }
  };
  const auto port_decls = graph.get_io();
  const auto count_pins = [](const auto& decls) {
    size_t bits = 0;
    for (const auto& decl : decls) {
      bits += std::max(1, int(decl.bits));
    }
    return bits;
  };
  const auto io_bits = count_pins(port_decls->get_input_pin_decls()) + count_pins(port_decls->get_output_pin_decls());

  constexpr double min_io_growth = 1.05;
  const bool check_escape
      = options.area_search && options.route_handoff && options.io_layers.empty() && options.tracks_file.empty() && io_bits >= Io_spread_policy::wide_count;
  const bool generated_rows = options.floorplan.empty() && (!previous || cached_reference);
  // Most of the cells must be those of the earlier version, or this is another design in the same work directory.
  const bool keep_floorplan = options.keep_floorplan && options.restart_seed && [&] {
    std::unordered_set<std::string_view> old;
    for (const auto& c : options.restart_seed->components) {
      old.insert(c.name);
    }
    return 2 * std::ranges::count_if(v.cells, [&](const auto& c) { return old.contains(c.name.view()); }) >= std::ptrdiff_t(v.cells.size());
  }();
  std::vector<ph::Component> imported_physical_cells;
  if (options.floorplan.empty() && previous) {
    v.fp = *previous;
  } else if (options.floorplan.empty()) {
    int64_t columns = 0, rows = 0, origin_x = 0, origin_y = 0;
    if (options.die.empty() && options.core.empty()) {
      // A large halo can consume the complete minimum-width frame. Reserve density capacity for padded macros as well as the
      // real standard cells. The density is the standard cells' spread target (ORFS PLACE_DENSITY): it divides their area
      // only, while the padded macros take their own area. A push-back to a lower utilization (the legalizer could not close
      // the core) grows the padded macros' share by the same ratio: two haloed macros that fit by area but not side by side
      // otherwise never get a larger core.
      const double std_area = std::max(0.0, area - macro_area);
      const double macro_growth
          = std::max(1.0, (options.requested_utilization > 0 ? options.requested_utilization : options.utilization) / options.utilization);
      // On the automatic search leave space to pack macros even when
      // their halos dominate the frame. Preserve explicit utilization.
      const double demand_area = options.area_search ? std::max(area, requested_macros) : area;
      const double core_area = std::max(demand_area / options.utilization, padded_macros * macro_growth + std_area / options.density);
      // A macro filling an entire axis has only one origin. Leave a site
      // and a row for track alignment before locking in the aspect ratio.
      if (options.area_search && padded_width && padded_height) {
        max_width = std::max(max_width, padded_width + sw);
        max_height = std::max(max_height, padded_height + rh);
      }
      // The tallest macro limits how wide a core of this area can be, just as the widest one limits how narrow it can be. Only a core
      // too small for both grows.
      const double width = std::min(std::sqrt(core_area * options.aspect), max_height > 0 ? core_area / max_height : std::numeric_limits<double>::infinity());
      columns = std::max<int64_t>(std::ceil(width / sw), (max_width + sw - 1) / sw);
      rows = std::max<int64_t>({2, static_cast<int64_t>(std::ceil(core_area / (columns * sw * rh))), (max_height + rh - 1) / rh});
      // A centered macro can split the remaining area into four strips, none of
      // which fits a cell. Before fixing its pose leave at least one whole row
      // stack above or below the halo, even when its edge falls between rows.
      if (options.area_search && padded_width && columns * sw - padded_width < 2 * cell_width) {
        const int64_t stack = (cell_height + rh - 1) / rh;
        // Side strips narrower than the widest cell cannot carry arbitrary
        // demand. Budget whole rows for the cells and one split boundary row.
        const int64_t demand = std::ceil(std_area / (double(columns) * sw * rh * options.density));
        rows = std::max(rows, (padded_height + rh - 1) / rh + std::max(2 * stack, demand + 1));
      }
      if (site_demand.size() > 1) {
        rows = std::max(rows, band_rows(columns, true).second);
      } else if (!site_demand.empty() && site_demand.begin()->second.span > 1) {
        // Even one SITE can mix heights. Reserve the actual occupied sites
        // including both padding strips across every row of a tall cell.
        rows = std::max(rows, band_rows(columns, false).second);
      }
      // Keep the same usable core area inside a die margin (six row heights by default): the edge rails
      // and their vias stay inside the die, so a downstream power grid reaches them, and IO pins on the die
      // edge get room to escape. The native power grid needs at least a site/row. Explicit frames are never
      // resized and must supply their own inset.
      {
        const double margin_um = options.core_margin < 0 ? 6.0 * rh / tech.dbu : options.core_margin;
        const auto margin = static_cast<int64_t>(std::llround(margin_um * tech.dbu));
        origin_x = ((margin + sw - 1) / sw) * sw;
        origin_y = ((margin + rh - 1) / rh) * rh;
        if (pg_profile) {
          origin_x = std::max<int64_t>(origin_x, sw);
          origin_y = std::max<int64_t>(origin_y, rh);
        }
      }
      if (keep_floorplan) {
        // The core of the last version, unless this one would fill it noticeably more or less than asked: a core that moves with every edit
        // moves all pins and memories with it. The search for a core does not tell apart cores that are so close either.
        // The die tells the size of that core. Its rows may be cut around the memories.
        const auto& die = options.restart_seed->die;
        const auto sites = [](double length, int64_t origin, int64_t step) -> int64_t {
          const auto inside = std::llround(length) - 2 * origin;
          return inside > 0 && inside % step == 0 ? inside / step : 0;
        };
        const auto across = die.xl || die.yl ? 0 : sites(die.xh, origin_x, sw), up = sites(die.yh, origin_y, rh);
        const auto use = [&](int64_t wide, int64_t high) { return area / (double(wide) * sw * high * rh); };
        if (across && up && across * sw >= max_width && up * rh >= max_height && std::abs(use(across, up) - use(columns, rows)) <= .02) {
          columns = across;
          rows = up;
        }
      }
      // IO resynthesis may reduce mapped area after an area-resume slice has
      // advanced the retained optimizer. Regenerating solely from that smaller
      // area would shrink its frame. Keep each generated extent monotonic;
      // imported/explicit frames below still follow their original contract.
      const bool has_movable_macro = std::ranges::any_of(v.cells, [&](const auto& cell) {
        return !cell.locked && cell.place.status != Status::FIXED && cell.place.status != Status::LOCKED
               && !tech.macros.at(cell.macro).klass.starts_with("CORE");
      });
      if (options.legroute && options.placement_session && options.completed_stage == Placement_stage::final && !options.fp_place && !has_movable_macro
          && !options.timing_seed && !options.retain_placement && !options.analyze_colors_only) {
        if (const auto retained = options.placement_session->current_layout()) {
          if (retained->xl != origin_x || retained->yl != origin_y || retained->site_width != sw || retained->row_height != rh) {
            throw std::runtime_error("retained generated placement requires unchanged core origin and site/row lattice");
          }
          columns = std::max(columns, int64_t(std::ceil((retained->xh - origin_x) / sw)));
          rows = std::max(rows, int64_t(std::ceil((retained->yh - origin_y) / rh)));
        }
      }
      // Cell area alone can produce too little perimeter for a small block
      // with wide ports. Check the same unreserved track slots as assign_io
      // before committing to the generated rows.
      // Area can fit a set of flops even when the rows are each a
      // site short of fitting two. Bound the width by whole cells.
      if (options.route_handoff && max_width * 2 > columns * sw && site_demand.size() == 1) {
        std::map<int64_t, int64_t, std::greater<>> wide;
        for (const auto& c : v.cells) {
          if (c.place.height == rh && 2 * c.place.width > columns * sw && tech.macros.at(c.macro).klass.starts_with("CORE")) {
            ++wide[(c.place.width + sw - 1) / sw];
          }
        }
        int64_t count = 0;
        for (const auto& [sites, n] : wide) {
          count += n;
          columns = std::max(columns, sites * ((count + rows - 1) / rows));
        }
      }
      // A port can have a free slot out in the die margin and still
      // lack a way into the core. For wide automatic interfaces budget
      // both the approach track and a neighboring track for turns. Count
      // only tracks facing rows and apply the same derate as the router.
      ph::Floorplan probe;
      probe.dbu = tech.dbu;
      for (;;) {
        probe.die = {0, 0, double(columns * sw + 2 * origin_x), double(rows * rh + 2 * origin_y)};
        probe.rows = {
            {"", site_name, origin_x, origin_y, columns, sw}
        };
        probe.tracks.clear();
        install_tracks(probe);
        auto slots = io_track_slots(tech, probe, banks, std::min(sw, rh), !options.io_layers.empty()).size();
        if (check_escape) {
          const auto approaches = io_track_slots(tech, probe, banks, std::min(sw, rh), false, {.min_tracks = Io_spread_policy::tracks});
          const auto facing = std::ranges::count_if(
              approaches, [&](const auto& p) { return (p.x >= origin_x && p.x < origin_x + columns * sw) || (p.y >= origin_y && p.y < origin_y + rows * rh); });
          // A sparser trial must relieve the pin ring too. Otherwise the
          // perimeter bound gives a wide interface the same congested frame
          // at every point in the area search. Linear track demand scales
          // with the square root of the requested area utilization.
          const double share = std::min(legroute_capacity_share(options), std::sqrt(options.utilization));
          slots = std::min(slots, size_t(facing * share));
        }
        if (slots >= io_bits) {
          v.fp.die = probe.die;
          break;
        }
        const double growth
            = std::clamp(double(io_bits) / std::max<size_t>(slots, 1), min_io_growth, check_escape ? 2. : std::numeric_limits<double>::infinity());
        columns = std::ceil(columns * growth);
        rows = std::ceil(rows * growth);
      }
    } else {
      // A benchmark-fixed frame (ORFS DIE_AREA/CORE_AREA, microns). The core snaps inward to the
      // site/row grid like OpenROAD's initialize_floorplan; utilization and aspect do not apply.
      const auto& die_um = options.die.empty() ? options.core : options.die;
      const auto& core_um = options.core.empty() ? options.die : options.core;
      const auto dbu = [&](double um) { return um * tech.dbu; };
      v.fp.die = {std::round(dbu(die_um[0])), std::round(dbu(die_um[1])), std::round(dbu(die_um[2])), std::round(dbu(die_um[3]))};
      const auto lo_x = static_cast<int64_t>(std::ceil(dbu(core_um[0]) / sw - 1e-9));
      const auto lo_y = static_cast<int64_t>(std::ceil(dbu(core_um[1]) / rh - 1e-9));
      const auto hi_x = static_cast<int64_t>(std::floor(dbu(core_um[2]) / sw + 1e-9));
      const auto hi_y = static_cast<int64_t>(std::floor(dbu(core_um[3]) / rh + 1e-9));
      origin_x = lo_x * sw;
      origin_y = lo_y * rh;
      columns = hi_x - lo_x;
      rows = hi_y - lo_y;
      if (columns < 1 || rows < 1) {
        throw std::runtime_error("synth.place.core holds no complete site/row");
      }
      if (origin_x < v.fp.die.xl || origin_y < v.fp.die.yl || (origin_x + columns * sw) > v.fp.die.xh || (origin_y + rows * rh) > v.fp.die.yh) {
        throw std::runtime_error("synth.place.core must lie inside synth.place.die");
      }
      if (area > double(columns * sw) * double(rows * rh)) {
        throw std::runtime_error(std::format("fixed core {} x {} um holds {:.1f} um2 of cells in {:.1f} um2", double(columns * sw) / tech.dbu,
                                             double(rows * rh) / tech.dbu, area / tech.dbu / tech.dbu,
                                             double(columns * sw) * double(rows * rh) / tech.dbu / tech.dbu));
      }
      if (must_width > columns * sw || must_height > rows * rh) {
        throw std::runtime_error("a mapped cell or macro halo does not fit in the fixed core");
      }
    }
    const bool grow = options.die.empty() && options.core.empty();
    auto [bands, reserved] = band_rows(columns, grow);
    if (site_demand.size() <= 1) {
      bands[site_name] = rows;
    } else {
      if (reserved > rows) {
        std::string required;
        for (const auto& [name, need] : site_demand) {
          required += std::format(" {} ({} x {})", need.master, bands.at(name), name);
        }
        throw std::runtime_error(std::format("fixed core has {} rows, requires{} before placement", rows, required));
      }
      const auto largest = std::ranges::max_element(site_demand, {}, [](const auto& entry) { return entry.second.sites; });
      bands[largest->first] += rows - reserved;
    }
    for (const auto& [name, count] : bands) {
      const bool flip = !site_demand.contains(name) || site_demand.at(name).flip;
      for (int64_t i = 0; i < count; ++i) {
        const auto row = int64_t(v.fp.rows.size());
        v.fp.rows.push_back(
            {"ROW_" + std::to_string(row), name, origin_x, origin_y + row * rh, columns, sw, flip && row % 2 ? Orientation::FS : Orientation::N});
      }
    }
    compatible(v.fp, true);
  } else {
    v.fp = *imported_frame;
    if (v.fp.design != graph.get_name()) {
      throw std::runtime_error("floorplan DEF DESIGN differs from selected top");
    }
  }
  if (input_frame) {
    // Physical-only obstacles survive both DEF import and subsequent in-memory
    // snapshots. An ECO can change the mapped cells, which are matched below.
    for (const auto& imported : v.fp.components) {
      const auto it = v.cell.find(imported.name);
      if (it == v.cell.end()) {
        if (const auto master = tech.macros.find(imported.macro); master != tech.macros.end() && fixed_physical_cell(imported, master->second)) {
          imported_physical_cells.push_back(imported);
          continue;
        }
        if (imported_frame && imported.place.status == Status::FIXED) {
          throw std::runtime_error("fixed DEF component absent from mapped netlist: " + imported.name);
        }
        continue;
      }
      if (!imported_frame) {
        continue;
      }
      auto& c = v.cells[it->second];
      if (imported.macro != c.macro) {
        // a two-row cell's rail twin (the frame's rows decided it in an earlier stage): the same cell, taken as is
        const auto t = options.multirow_templates.find(c.macro);
        if (t == options.multirow_templates.end() || t->second.rail_twin != imported.macro) {
          // pass.pcrs names a tree cell after what it drives and sizes it for the placement it is given: the
          // same cell may come back one size up or down. The netlist's master is the one that counts.
          if (pcrs::instance_leaf(c.name).starts_with("__pcrs_rst")) {
            continue;
          }
          throw std::runtime_error("floorplan cell master mismatch: " + c.name);
        }
        take_rail_twin(v, it->second, imported.macro);
      }
      if (imported.place.status == Status::FIXED) {
        auto p = imported.place;
        p.width = c.place.width;
        p.height = c.place.height;
        c.place = p;
        if (options.fixed_macro_off_track && !options.own_frame && ph::hard_macro(tech.macros.at(c.macro))) {
          v.off_track_macros.insert(c.name);
        }
      }
    }
  }
  v.original_row_frame = prepare_rows(tech, v.fp, std::move(imported_physical_cells));
  // When ports set the perimeter, use the extra rows to spread the
  // cells. Recompute this for the final placement too, since it can
  // inherit a frame built by an earlier stage. Keep explicit densities,
  // fixed frames and the separate macro/halo area model intact.
  if (check_escape && options.density_from_utilization && options.generated_core && macro_area == 0
      && std::sqrt(options.utilization) < legroute_capacity_share(options)) {
    double rows_area = 0;
    for (const auto& row : v.fp.rows) {
      rows_area += double(row.count) * sw * rh;
    }
    // Rounding the cell-only frame to whole sites and rows also makes it
    // slightly larger. Only a full perimeter growth step warrants changing
    // the density. The pin fit above grows both dimensions together.
    if (rows_area > 0 && rows_area * options.utilization >= area * min_io_growth * min_io_growth) {
      automatic_options->density = std::min(options.density, area / rows_area + .05);
    }
  }
  if (automatic_options && (!options.die.empty() || !options.core.empty() || (!options.floorplan.empty() && !options.own_frame))) {
    // A frame this run did not size can be as full as the requested GP target density, or fuller: the overflow goal
    // is then out of reach, GP spends its iterations spreading and never trades density for wirelength. Target what
    // the frame holds plus a quarter of what it has left (the ORFS lower-bound-plus-addon rule). A sparse frame keeps
    // any target, however low. An incremental trial inside the frame this run generated (own_frame) is not such a
    // frame: it was sized from the target and legalized under the hard bin cap, and an edit that no longer fits
    // under that cap is refused, not let through by a cap raised for the trial alone.
    double row_area = 0;
    for (const auto& row : v.fp.rows) {
      row_area += double(row.count) * sw * rh;
    }
    std::vector<ph::Rect> given;
    double movable_macros = 0;
    for (const auto& c : v.cells) {
      if (!ph::hard_macro(tech.macros.at(c.macro))) {
        continue;
      }
      const auto& p = c.place;
      if (c.place.status == Status::FIXED || c.place.status == Status::LOCKED) {
        given.push_back({double(p.x - v.halo_x), double(p.y - v.halo_y), double(p.x + p.width + v.halo_x), double(p.y + p.height + v.halo_y)});
      } else {
        movable_macros += double(p.width + 2 * pad_x) * double(p.height + 2 * pad_y);
      }
    }
    const auto& bottom = v.fp.rows.front();  // prepare_rows left one rectangle
    const ph::Rect core{double(bottom.x), double(bottom.y), double(bottom.x + bottom.count * bottom.step), double(v.fp.rows.back().y + rh)};
    const double free_area = row_area - covered_area(v.fp.blockages, given, core) - movable_macros;
    if (free_area > 0) {
      const double held = std::min(1., (area - macro_area) / free_area);
      if (options.density < 1.15 * held) {
        // Just above what the frame holds: a routability restart that lowered the target must not come back at held + a
        // quarter of the rest (0.50), denser than it asked for.
        const double raised = std::min({1.15 * held, held + .25 * (1 - held), std::nextafter(1.0, 0.0)});
        livehd::diag::outcome("pass.place", "place-density", "progress")
            .msg("synth.place.density={:.3f} is too low for a fixed frame holding {:.3f}; using {:.3f}", options.density, held, raised)
            .emit();
        automatic_options->density = raised;
        // the legalizer's bin cap stays above the GP target, as it must
        automatic_options->terminal_legalize_options.max_density = std::max(options.terminal_legalize_options.max_density, std::min(1.0, raised + .05));
      }
    }
  }
  if ((options.macro_transparency.enabled() || options.vanished_memory)
      && std::any_of(v.fp.blockages.begin(), v.fp.blockages.end(), [](const auto& b) { return !b.soft; })) {
    throw std::invalid_argument("hard DEF placement blockages require opaque fixed macros until mask opacity is independent");
  }
  if (previous) {
    std::map<std::string, const ph::Component*> old;
    for (const auto& c : previous->components) {
      old.emplace(c.name, &c);
    }
    std::vector<size_t> fresh;  // cells the previous placement does not have (pass.pcrs may rename a whole tree)
    for (auto& c : v.cells) {
      const auto it = old.find(c.name);
      if (it == old.end() && c.place.status == Status::UNPLACED && !options.changed_cells.empty()) {
        fresh.push_back(size_t(&c - v.cells.data()));
      }
      if (it != old.end()) {
        const auto source_orientation = c.place.orientation;
        c.place.x = it->second->place.x;
        c.place.y = it->second->place.y;
        c.place.orientation = it->second->place.orientation;
        if (c.macro == it->second->macro) {
          // Persisted H2D FIXED positions are a cache frame, not new user
          // constraints. Restore them through the macro cache after matching
          // the original movable-macro fingerprint.
          const bool cached_macro = macro_active && cached_reference && !tech.macros.at(c.macro).klass.starts_with("CORE") && c.place.status != Status::FIXED
                                    && c.place.status != Status::LOCKED;
          c.place.status = cached_macro ? Status::PLACED : it->second->place.status;
          if (cached_macro) {
            // The solved orientation changes pin geometry in the fingerprint.
            // Reuse must compare the original movable-macro inputs first.
            c.place.orientation = source_orientation;
          }
        } else {
          c.place.status = Status::PLACED;
        }
      }
    }
    // A new cell starts in the middle of the placed cells it shares nets with (each net counts once, by the middle of
    // its placed pins), so a renamed tree of a hundred flops does not start on one point. Two rounds let a new cell
    // follow a new neighbour; a cell with no placed neighbour takes the first changed cell's place.
    if (!fresh.empty()) {
      std::unordered_map<std::string_view, size_t> index_of;
      index_of.reserve(v.cells.size());
      for (size_t i = 0; i < v.cells.size(); ++i) {
        index_of.emplace(v.cells[i].name.view(), i);
      }
      std::unordered_map<size_t, size_t> slot;
      for (size_t k = 0; k < fresh.size(); ++k) {
        slot.emplace(fresh[k], k);
      }
      std::vector<std::vector<size_t>> fresh_nets(fresh.size());  // per new cell: its nets, as cell lists
      std::vector<std::vector<size_t>> net_cells;
      constexpr size_t max_degree = 64;  // a broadcast net says little about where one load goes
      for (const auto& [driver, sinks] : v.nets) {
        if (sinks.size() + 1 > max_degree) {
          continue;
        }
        std::vector<size_t> cells;
        std::vector<size_t> mine;
        if (const auto it = index_of.find(driver.instance.view()); it != index_of.end()) {
          cells.push_back(it->second);
        }
        for (const auto& s : sinks) {
          if (const auto it = index_of.find(s.instance.view()); it != index_of.end()) {
            cells.push_back(it->second);
          }
        }
        for (const auto ci : cells) {
          if (const auto it = slot.find(ci); it != slot.end()) {
            mine.push_back(it->second);
          }
        }
        if (mine.empty()) {
          continue;
        }
        net_cells.push_back(std::move(cells));
        for (const auto k : mine) {
          fresh_nets[k].push_back(net_cells.size() - 1);
        }
      }
      std::vector<char> placed(fresh.size(), 0);
      for (int round = 0; round < 2; ++round) {
        std::vector<std::pair<int64_t, int64_t>> at(fresh.size());
        std::vector<char> found(fresh.size(), 0);
        for (size_t k = 0; k < fresh.size(); ++k) {
          double sx = 0, sy = 0;
          int nets_used = 0;
          for (const auto ni : fresh_nets[k]) {
            double nx = 0, ny = 0;
            int pins = 0;
            for (const auto ci : net_cells[ni]) {
              if (ci == fresh[k] || v.cells[ci].place.status == Status::UNPLACED) {
                continue;
              }
              const auto& p = v.cells[ci].place;
              nx += double(p.x) + double(p.width) / 2;
              ny += double(p.y) + double(p.height) / 2;
              ++pins;
            }
            if (pins > 0) {
              sx += nx / pins;
              sy += ny / pins;
              ++nets_used;
            }
          }
          if (nets_used > 0) {
            auto& c = v.cells[fresh[k]];
            at[k] = {int64_t(std::llround(sx / nets_used - double(c.place.width) / 2)), int64_t(std::llround(sy / nets_used - double(c.place.height) / 2))};
            found[k] = 1;
          }
        }
        for (size_t k = 0; k < fresh.size(); ++k) {  // a round reads only what the round before placed
          if (found[k]) {
            auto& c = v.cells[fresh[k]];
            c.place.x = at[k].first;
            c.place.y = at[k].second;
            c.place.status = Status::PLACED;
            placed[k] = 1;
          }
        }
      }
      for (size_t k = 0; k < fresh.size(); ++k) {
        if (placed[k]) {
          continue;
        }
        auto& c = v.cells[fresh[k]];
        for (const auto& name : options.changed_cells) {
          if (const auto anchor = old.find(name); anchor != old.end()) {
            c.place.x = anchor->second->place.x;
            c.place.y = anchor->second->place.y;
            c.place.status = Status::PLACED;
            break;
          }
        }
      }
    }
  }
  const auto* learned = options.learned_seed.get();
  if (learned && (learned->dbu != v.fp.dbu || learned->die != v.fp.die)) {
    learned = nullptr;  // a larger core needs a new pin and macro frame
    diag::stat("pass.place", "place-learned-start", "progress").msg("the learned start belongs to another core, and the cells start without it").emit();
  }
  // In a chunk with a single hard macro the learned legal pose is the
  // complete macro frame. Validate it exactly like a supplied fixed pose.
  std::vector<Macro_pose> singleton;
  const auto* fixed_poses = options.fixed_macro_poses.get();
  if (learned && !fixed_poses && options.completed_stage == Placement_stage::final) {
    for (const auto& c : learned->components) {
      const auto master = tech.macros.find(c.macro);
      if (master != tech.macros.end() && ph::hard_macro(master->second)) {
        singleton.push_back(
            {c.name.str(), c.macro.str(), ph::orientation_name(c.place.orientation), double(c.place.x) / tech.dbu, double(c.place.y) / tech.dbu});
      }
    }
    if (singleton.size() == 1) {
      fixed_poses = &singleton;
    }
  }
  std::map<std::string, std::string> rebound_macro_names;
  if (fixed_poses) {
    std::unordered_map<std::string_view, const ph::Component*> fixed_input;
    if (imported_frame && !options.own_frame) {
      for (const auto& c : imported_frame->components) {
        if (c.place.status == Status::FIXED || c.place.status == Status::LOCKED) {
          fixed_input.emplace(c.name, &c);
        }
      }
    }
    std::unordered_map<std::string_view, Cell*> macros;
    for (auto& c : v.cells) {
      if (ph::hard_macro(tech.macros.at(c.macro)) && ph::placement_mask({c.name, c.macro, c.place}, tech) == ph::Placement_mask::none) {
        macros.emplace(c.name.view(), &c);
      }
    }
    std::map<std::string, Cell*> logical;
    std::set<Cell*> applied;
    for (const auto& pose : *fixed_poses) {
      Cell* candidate = nullptr;
      if (auto it = macros.find(pose.name); it != macros.end()) {
        candidate = it->second;
      } else if (pose.name.find(gu::transparent_instance_prefix) != std::string::npos) {
        // Anonymous synthesis region numbers can change between clean builds. Only remove
        // generated wrapper components, and only accept an unambiguous logical identity.
        if (logical.empty()) {
          for (auto [name, cell] : macros) {
            auto [entry, unique] = logical.emplace(gu::logical_hier_name(name, true), cell);
            if (!unique) {
              entry->second = nullptr;
            }
          }
        }
        if (auto bound = logical.find(gu::logical_hier_name(pose.name, true)); bound != logical.end()) {
          candidate = bound->second;
        }
      }
      if (!candidate || !applied.insert(candidate).second) {
        throw std::invalid_argument("placement state macro absent or ambiguous in mapped design: " + pose.name);
      }
      auto& c = *candidate;
      rebound_macro_names.emplace(pose.name, c.name.str());
      const auto& m = tech.macros.at(c.macro);
      const auto x = ph::rounded_dbu(pose.x_um * tech.dbu, 1e-6), y = ph::rounded_dbu(pose.y_um * tech.dbu, 1e-6);
      const auto o = ph::parse_orientation(pose.orientation);
      const bool oriented = ph::orientation_allowed(m, o) || (m.virtual_proxy && !ph::swaps_axes(o));  // a proxy is synthetic
      if ((!pose.master.empty() && pose.master != c.macro) || !x || !y || !oriented) {
        throw std::invalid_argument("placement state master, coordinate or orientation is incompatible with " + pose.name);
      }
      const auto original = fixed_input.find(c.name.view());
      if (original != fixed_input.end()) {
        const auto& p = original->second->place;
        if (p.x != *x || p.y != *y || p.orientation != o) {
          throw std::invalid_argument("placement state conflicts with fixed floorplan macro: " + pose.name);
        }
      }
      const ph::Rect body{double(*x), double(*y), double(*x) + c.place.width, double(*y) + c.place.height};
      const auto& row = v.fp.rows.front();
      if (body.xl < row.x || body.xh > row.x + row.step * row.count || body.yl < row.y || body.yh > v.fp.rows.back().y + rh) {
        throw std::invalid_argument("placement state macro outside the core: " + pose.name);
      }
      // Only the inferred row cut under its original body is allowed. An authored hard rectangle
      // remains an exclusion even when the saved and originally fixed poses happen to agree.
      const auto& blockages = original != fixed_input.end() && v.original_row_frame ? v.original_row_frame->blockages : v.fp.blockages;
      if (std::ranges::any_of(blockages,
                              [&](const auto& b) { return !b.soft && std::ranges::any_of(b.rectangles, [&](const auto& r) { return r.overlaps(body); }); })) {
        throw std::invalid_argument("placement state macro overlaps a hard floorplan exclusion: " + pose.name);
      }
      c.place.x = *x;
      c.place.y = *y;
      c.place.orientation = o;
      c.place.status = Status::FIXED;
    }
  }
  // A local resynthesis or repair trial already carries the accepted
  // placement in previous. Replaying the original start map here moves
  // every untouched cell back to its provisional macro-plan position.
  if (!options.seed_file.empty() && !options.restart_seed && !options.previous && !options.retain_placement && !options.timing_seed) {
    // Initial positions only: nothing here is fixed. They are the restart seed of this run, so they are applied
    // where a restart seed is (after the default positions of unplaced cells) and global placement starts from them
    // instead of from the prototype that places the IOs of a fresh design.
    std::map<std::string, std::pair<int64_t, int64_t>> seeds;
    std::istringstream lines(file_text(options.seed_file));
    for (std::string line; std::getline(lines, line);) {
      std::istringstream f(line);
      std::string name;
      int64_t x = 0, y = 0;
      if (std::getline(f, name, '\t') && (f >> x >> y)) {
        seeds.emplace(std::move(name), std::pair{x, y});
      }
    }
    auto seed = std::make_shared<ph::Floorplan>();
    for (const auto& c : v.cells) {
      // synthesis wraps the cells of a read-back netlist in generated modules (`__flat___sub_16.<instance>`)
      auto it = seeds.find(c.name);
      for (std::string_view name = c.name; it == seeds.end() && name.starts_with("__flat_") && name.contains('.');) {
        name.remove_prefix(name.find('.') + 1);
        it = seeds.find(std::string(name));
      }
      if (it != seeds.end() && !c.locked && c.place.status != Status::FIXED && c.place.status != Status::LOCKED) {
        auto place = c.place;
        place.x = it->second.first;
        place.y = it->second.second;
        seed->components.push_back({c.name, c.macro, place});
      }
    }
    automatic_options->restart_seed = std::move(seed);
  }
  install_tracks(v.fp);
  // Once for a netlist: timing seeds, later stages and edits place the same cells again.
  if (!options.timing_seed && !options.retain_placement && !options.previous && (!options.restart_seed || !options.seed_file.empty())) {
    if (options.route_handoff) {
      warn_pins_off_tracks(v, tech, options.legroute_options.route_layers);
    }
    if (options.fixed_macro_off_track) {
      warn_macros_off_tracks(v, tech);
    }
  }
  align_memory_proxy_pins(tech, v.fp);
  // Pin alignment determines the generated LEF contents. Use those exact
  // bytes for the later routed handoff.
  const auto proxy_lef = memory_proxy_lef(memories, tech);
  std::unordered_map<std::string, ph::Terminal> imported_terms;
  for (auto& t : v.fp.terminals) {
    if (options.preserve_imported_io && !options.own_frame && t.status == Status::PLACED) {
      t.status = Status::FIXED;
    }
    imported_terms.emplace(t.name, std::move(t));
  }
  v.fp.terminals.clear();
  v.fp.components.clear();
  if (options.boundarypins.enabled) {
    for (const auto& net : v.fp.nets) {
      if (const auto identity = indexed_bus_bit(net.name)) {
        for (const auto& pin : net.connections) {
          v.bus_names[{pin.instance, pin.pin, -1}] = *identity;
        }
      }
    }
  }
  v.fp.nets.clear();
  std::map<std::string, Pin> top_pins;
  // Terminals whose position came from the floorplan/previous frame; only the
  // rest get the default spread (and, on the ECO path, a slot from assign_io).
  std::unordered_set<std::string> imported_pos;
  // Seed a new side pin on the same bank that assign_io uses for its edge slots.
  const auto side_bank = std::ranges::find(banks, false, &Io_bank::vertical);
  auto add_terminal = [&](Pin p, const std::string& name, const std::string& direction, const std::string& bus, int bit) {
    ph::Terminal t;
    t.name = name;
    t.direction = direction;
    t.status = Status::PLACED;
    t.x = std::llround((v.fp.die.xl + v.fp.die.xh) / 2);
    t.y = std::llround(v.fp.die.yl);
    if (side_bank == banks.end() || side_bank->layer.empty()) {
      throw std::runtime_error("LEF has no horizontal signal routing layer for IO pins");
    }
    const double half = std::max(1.0, std::round(tech.layers.at(side_bank->layer).width * tech.dbu / 2));
    t.shapes.push_back({
        side_bank->layer, {-half, -half, half, half}
    });
    if (const auto it = imported_terms.find(name); it != imported_terms.end()) {
      const bool adjustable = (options.fp_place && options.fp_pin_adjust) || options.macro_pin_adjust;
      if (it->second.status != Status::FIXED && !previous && !adjustable) {
        throw std::runtime_error("floorplan PINS must be FIXED unless IO adjustment is enabled: " + name);
      }
      if (it->second.status != Status::UNPLACED) {
        t = it->second;
        t.direction = direction;
        imported_pos.insert(name);
      }
      // UNPLACED declares a port, not a position or an explicit constraint.
      // Keep the generated legal-layer shape and default perimeter seed; the
      // initial spread/IO assignment must treat it like any new movable pin.
    }
    top_pins.emplace(name, p);
    v.fp.terminals.push_back(std::move(t));
    v.io_buses.push_back(bus);
    v.io_bits.push_back(bit);
  };
  auto io = graph.get_io();
  for (const auto& d : io->get_input_pin_decls()) {
    const auto p = graph.get_input_pin(d.name);
    for (int b = 0; b < std::max(1, static_cast<int>(d.bits)); ++b) {
      add_terminal(p, bit_name(d.name, std::max(1, static_cast<int>(d.bits)), b), "INPUT", d.name, b);
    }
  }
  for (const auto& d : io->get_output_pin_decls()) {
    const auto p = graph.get_output_pin(d.name);
    const auto drivers = p.get_driver_pins();
    if (drivers.size() != 1 && !unresolved_pins.contains({"PIN", d.name})) {
      throw std::runtime_error("top output needs exactly one driver: " + d.name);
    }
    for (int b = 0; b < std::max(1, static_cast<int>(d.bits)); ++b) {
      auto name = bit_name(d.name, std::max(1, static_cast<int>(d.bits)), b);
      add_terminal(p, name, "OUTPUT", d.name, b);
    }
  }
  // Start with distributed side pins so the first GP does not pull every
  // cell toward one die edge. The subsequent Hungarian assignment may move
  // these pins to any available edge slot.
  for (const auto* direction : {"INPUT", "OUTPUT"}) {
    size_t count = 0, index = 0;
    for (const auto& terminal : v.fp.terminals) {
      if (terminal.direction == direction && terminal.status != Status::FIXED && !imported_pos.contains(terminal.name)) {
        ++count;
      }
    }
    for (auto& terminal : v.fp.terminals) {
      if (terminal.direction == direction && terminal.status != Status::FIXED && !imported_pos.contains(terminal.name)) {
        terminal.x = std::llround(std::string_view(direction) == "INPUT" ? v.fp.die.xl : v.fp.die.xh);
        terminal.y = std::llround(v.fp.die.yl + (++index) * (v.fp.die.yh - v.fp.die.yl) / (count + 1));
      }
    }
  }
  // Constants remain logical constants in the graph. Instantiate real tie cells
  // for the physical view and graph so DEF/Verilog/STA share the same netlist.
  if (v.nets.contains(Endpoint{{}, {}, 0}) || v.nets.contains(Endpoint{{}, {}, 1})) {
    // The generated N/FS decision above only saw the mapped cells. If a needed
    // tie cannot flip (no X-symmetric candidate exists), generated rows fall
    // back to all-N; imported or caller-supplied previous FS rows cannot use it.
    const bool fs_rows = std::any_of(v.fp.rows.begin(), v.fp.rows.end(), [](const auto& r) { return r.orientation == Orientation::FS; });
    for (int value = 0; value < 2 && fs_rows; ++value) {
      if (tie_cells[value] && tie_cells[value]->flipless && v.nets.contains(Endpoint{{}, {}, value})) {
        if (generated_rows) {
          for (auto& row : v.fp.rows) {
            row.orientation = Orientation::N;
          }
          if (v.original_row_frame) {
            // Private cached rows may change orientation with the generated
            // solve. Explicit imported/previous rows never enter this branch.
            auto frame = std::make_shared<Input_row_frame>(*v.original_row_frame);
            for (auto& row : frame->rows) {
              row.orientation = Orientation::N;
            }
            v.original_row_frame = std::move(frame);
          }
          // A cached frame already seeded its CORE cells with the old FS flips.
          for (auto& c : v.cells) {
            (void)apply_row_orientation(c, tech, Orientation::N);
          }
        } else {
          tie_cells[value].reset();
        }
      }
    }
  }
  // Each physical pin/bit, or group of neighbours, owns its driver.
  // Keep an imported tie (identified by its Liberty function) of one group, and
  // split wider ones before GP unless a fixed-netlist replay explicitly
  // preserves their topology. Additional names depend on the user, so refresh
  // and cache rounds cannot accidentally merge local sources back into a global
  // constant net.
  std::set<Endpoint> preserved_ties;
  if (options.preserve_imported_ties) {
    for (const auto& [driver, sinks] : v.nets) {
      if (characterized_ties.contains(driver) && sinks.size() > 1) {
        preserved_ties.insert(driver);
      }
    }
  }
  std::map<Endpoint, Pin> tie_drivers;
  std::map<Endpoint, std::vector<Endpoint>> constant_nets;
  const auto tied = [&](const Endpoint& e) { return e.constant >= 0 || (characterized_ties.contains(e) && !preserved_ties.contains(e)); };
  std::array<size_t, 2> untied_loads{0, 0};
  for (auto it = v.nets.begin(); it != v.nets.end();) {
    auto& [driver, sinks] = *it;
    const bool no_cell = driver.constant >= 0 && options.ignore_tie && !tie_cells[driver.constant];
    if (no_cell || (driver.constant >= 0 && tie_cells[driver.constant] && options.cell_constants == Cell_constants::logical)) {
      const auto literal = gu::create_const(graph, *Dlop::create_integer(driver.constant));
      const auto logical = std::erase_if(sinks, [&](const Endpoint& sink) {
        if (!no_cell && !waits(sink)) {
          return false;
        }
        v.logical_ties.emplace(sink, driver.constant);
        tie_drivers.emplace(sink, literal);
        return true;
      });
      untied_loads[driver.constant] += no_cell ? logical : 0;
      if (sinks.empty()) {
        it = v.nets.erase(it);
        continue;
      }
    }
    if (tied(driver)) {
      constant_nets.emplace(driver, sinks);
    }
    ++it;
  }
  for (int value = 0; value < 2; ++value) {
    if (untied_loads[value]) {
      livehd::diag::warn("pass.place", "missing-tie-cell", "unsupported")
          .msg(
              "No usable constant-{} tie cell. With synth.place.debug_allow_no_tie_cell=true, {} {} physically undriven. "
              "Placement and timing are estimates only. The layout cannot be fabricated.",
              value, untied_loads[value], untied_loads[value] == 1 ? "load remains" : "loads remain")
          .emit();
    }
  }
  std::map<std::pair<std::string_view, std::string_view>, const ph::Component*> previous_ties;
  if (!constant_nets.empty() && previous) {
    for (const auto& old : previous->components) {
      if (v.constant_masters.contains(old.macro)) {
        previous_ties.insert_or_assign({old.name, old.macro}, &old);
      }
    }
  }
  bool unplaced_ties = false;  // among placed cells
  for (const auto& [constant_driver, sinks] : constant_nets) {
    const bool imported = constant_driver.constant < 0;
    const int value = imported ? int(characterized_ties.at(constant_driver).value) : constant_driver.constant;
    std::string master_name, output;
    if (imported) {
      master_name = v.cells.at(v.cell.at(constant_driver.instance)).macro;
      output = constant_driver.pin;
    } else {
      if (!tie_cells[value]) {
        throw std::runtime_error(std::format("no usable Liberty/LEF constant-{} driver (flipped FS rows need a SYMMETRY X master)", value));
      }
      master_name = tie_cells[value]->cell.name;
      output = tie_cells[value]->output;
    }
    const auto tie_io = constant_cell_io(library, master_name, imported ? nullptr : &tie_cells[value]->cell);
    v.nets.erase(constant_driver);
    const auto groups = tie_groups(sinks, master_name, output);
    for (size_t group = 0; group < groups.size(); ++group) {
      const auto& target = sinks[groups[group].front()];
      const auto base = imported ? constant_driver.instance.str() : std::string(value ? "__place_tiehi" : "__place_tielo");
      const auto name = imported && group == 0 ? base : std::format("{}_{:016x}", base, hash_text(target.instance + ":" + target.pin));
      const auto existing = v.cell.find(name);
      Node node;
      if (existing != v.cell.end()) {
        const auto& cell = v.cells.at(existing->second);
        if (cell.macro != master_name) {
          throw std::runtime_error("tie cell master mismatch: " + name);
        }
        node = cell.node;
      } else {
        node = graph.create_node();
        gu::set_type_op(node, Ntype_op::Sub);
        node.set_subnode(tie_io);
        node.set_name(name);
        const auto& master = tech.macros.at(master_name);
        Ann_place place(0, 0, std::llround(master.width * tech.dbu), std::llround(master.height * tech.dbu));
        if (const auto old = previous_ties.find({name, master_name}); old != previous_ties.end()) {
          place = old->second->place;
        } else {
          unplaced_ties |= options.cell_constants == Cell_constants::shared;
        }
        v.cell.emplace(name, v.cells.size());
        v.cells.push_back({node, name, master_name, "__ties", place});
        // A generated tie has no synthesis color. Charge its area to
        // the same consumer that names the source, including a memory
        // input. Otherwise a large group of unrelated constants can
        // occupy an entire worker with no useful logic.
        if (options.fp_chunks && options.chunk_adaptive_aspect) {
          if (auto it = v.cell.find(target.instance); it != v.cell.end()) {
            const auto& load = v.cells[it->second];
            gu::Color_group::copy(load.node, node);
            gu::Placement_block::copy(load.node, node);
            if (gu::Placement_block::has(load.node)) {
              v.cells.back().block = load.block;
            }
          }
        }
      }
      auto driver = node.create_driver_pin(output);
      gu::set_bits(driver, 1);
      for (size_t i : groups[group]) {
        tie_drivers.emplace(sinks[i], driver);
        v.nets[{name, output, -1}].push_back(sinks[i]);
      }
    }
  }
  previous_ties.clear();
  // Keep existing logical constants unless the resolver refined X to zero.
  // In that case the graph must also get the resolved value, including inside buses.
  const auto driver_changed = [&](const Endpoint& endpoint, const Pin& driver) {
    if (driver.is_const()) {
      return endpoint.constant == 0 && resolver.unknown_tied() != 0;
    }
    return endpoint != Endpoint{std::string(driver.get_master_node().get_name()), pin_name(driver), -1};
  };
  // Materialize tie sources inside bus aliases too, including memory ports.
  // Timing, DEF and the saved logical graph must see the same bit connectivity.
  for (const auto& c : v.cells) {
    for (auto sink : c.node.inp_pins_snapshot()) {
      const bool memory = memories.contains(c.node.get_debug_nid());
      if (memory && !state_proxy_input(c.node, sink.get_port_id())) {
        continue;
      }
      const auto drivers = sink.get_driver_pins();
      if (drivers.size() != 1) {
        continue;
      }
      const auto original = drivers.front();
      int width = std::max(1, gu::bits_of(original));
      bool scalar = false;
      if (!memory) {
        const auto name = pin_name(sink);
        const auto& macro = tech.macros.at(c.macro);
        if (macro.pins.contains(name)) {
          width = 1;
          scalar = true;
        } else {
          width = 0;
          while (macro.pins.contains(std::format("{}[{}]", name, width))) {
            ++width;
          }
        }
      }
      // Name sink bits as the net builder does: a LEF bus with only D[0] keeps
      // its index even though the bus is one bit wide.
      const auto tie_sink_pin = [&](int b) {
        return memory ? memory_pin(sink.get_port_id(), b, false) : scalar ? pin_name(sink) : std::format("{}[{}]", pin_name(sink), b);
      };
      std::vector<bool> constants;
      bool changed = false;
      for (int b = 0; b < width; ++b) {
        const auto endpoint = resolver.bit(original, b);
        const bool constant = tied(endpoint);
        constants.push_back(constant);
        if (constant) {
          const auto physical_pin = tie_sink_pin(b);
          const auto driver = tie_drivers.at(Endpoint{c.name, physical_pin, -1});
          changed |= driver_changed(endpoint, driver);
        }
      }
      if (!changed) {
        continue;
      }
      std::vector<Pin> values;
      for (int b = 0; b < width; ++b) {
        if (constants[b]) {
          values.push_back(tie_drivers.at(Endpoint{c.name, tie_sink_pin(b), -1}));
        } else {
          values.push_back(width == 1 ? original : one_bit_of(graph, original, b));
        }
      }
      gu::drop_drivers(sink);
      if (width == 1) {
        sink.connect_driver(values.front());
      } else {
        auto concat = gu::create_typed_node(graph, Ntype_op::Concat);
        const auto one = gu::create_const(graph, *Dlop::create_integer(1));
        for (int lane = 0; lane < width; ++lane) {
          concat.create_sink_pin(2 * lane).connect_driver(values[width - 1 - lane]);
          concat.create_sink_pin(2 * lane + 1).connect_driver(one);
        }
        auto out = concat.create_driver_pin(0);
        gu::set_bits(out, width);
        gu::set_unsign(out);
        sink.connect_driver(out);
      }
    }
  }
  // Top-level constant bits need the same physical tie sources as cell inputs.
  // Otherwise DEF/RC names a tie while STA connects that output to a const net.
  for (const auto& decl : graph.get_io()->get_output_pin_decls()) {
    if (unresolved_pins.contains({"PIN", decl.name})) {
      continue;
    }
    auto target = graph.get_output_pin(decl.name);
    const auto drivers = target.get_driver_pins();
    if (drivers.size() != 1) {
      throw std::runtime_error("top output needs exactly one driver: " + std::string(decl.name));
    }
    const auto original = drivers.front();
    const int width = std::max(1, int(decl.bits));
    std::vector<bool> constants;
    bool changed = false;
    for (int b = 0; b < width; ++b) {
      const auto endpoint = resolver.bit(original, b);
      const bool constant = tied(endpoint);
      constants.push_back(constant);
      if (constant) {
        const auto driver = tie_drivers.at(Endpoint{"PIN", bit_name(decl.name, width, b), -1});
        changed |= driver_changed(endpoint, driver);
      }
    }
    if (!changed) {
      continue;
    }
    std::vector<Pin> values;
    for (int b = 0; b < width; ++b) {
      if (constants[b]) {
        values.push_back(tie_drivers.at(Endpoint{"PIN", bit_name(decl.name, width, b), -1}));
      } else {
        values.push_back(width == 1 ? original : one_bit_of(graph, original, b));
      }
    }
    gu::drop_drivers(target);
    if (width == 1) {
      target.connect_driver(values.front());
    } else {
      auto concat = gu::create_typed_node(graph, Ntype_op::Concat);
      const auto one = gu::create_const(graph, *Dlop::create_integer(1));
      for (int lane = 0; lane < width; ++lane) {
        concat.create_sink_pin(2 * lane).connect_driver(values[width - 1 - lane]);
        concat.create_sink_pin(2 * lane + 1).connect_driver(one);
      }
      auto out = concat.create_driver_pin(0);
      gu::set_bits(out, width);
      gu::set_unsign(out);
      target.connect_driver(out);
    }
  }
  // A saved DEF includes the physical tie cells materialized above. Validate
  // the complete inventory only now, so re-importing the original mapped graph
  // does not mistake those generated cells for extra netlist components.
  if (options.retain_placement) {
    std::map<std::string, const ph::Component*> old;
    for (const auto& c : previous->components) {
      old.emplace(c.name, &c);
    }
    if (v.original_row_frame) {
      for (const auto& c : v.original_row_frame->physical_cells) {
        old.erase(c.name.str());
      }
    }
    if (old.size() != v.cells.size()) {
      throw std::runtime_error("timing snapshot component count differs from netlist");
    }
    for (const auto& c : v.cells) {
      const auto it = old.find(c.name);
      if (it == old.end() || it->second->macro != c.macro || it->second->place.status == Status::UNPLACED || c.place.status == Status::UNPLACED) {
        throw std::runtime_error("timing snapshot requires every mapped cell placed with its original master: " + c.name);
      }
    }
  }
  for (auto& c : v.cells) {
    if (c.place.status == Status::UNPLACED || (v.centroids && !c.locked && c.place.status != Status::FIXED && c.place.status != Status::LOCKED)) {
      const auto h = hash_text(c.name);
      const auto& row = v.fp.rows[(h >> 32) % v.fp.rows.size()];
      c.place.x = row.x + static_cast<int64_t>(h % std::max<int64_t>(1, row.count - c.place.width / sw + 1)) * sw;
      c.place.y = row.y;
    }
  }
  if (options.cell_stage && options.cell_halo && !options.timing_seed && !options.retain_placement) {
    auto frame = v.fp;
    for (const auto& c : v.cells) {
      if (!tech.macros.at(c.macro).klass.starts_with("CORE")) {
        frame.components.push_back({c.name, c.macro, c.place});
      }
    }
    check_macro_halo(tech, frame, options);
  }
  std::optional<Macro_run> macro_run;
  dp::Design macro_report_design;
  std::vector<mp::NodeInfo> macro_report_info;
  bool macro_solved = false;
  // Resynthesis and workdir restarts both restore coordinates only. A pin can
  // change edges on the same die, where the resized-core track pass won't run.
  std::optional<std::pair<std::string, std::string>> seed_layers;
  if (options.restart_seed && options.io_layers.empty() && (options.route_handoff || options.legroute_options.history)) {
    seed_layers = automatic_io_layers(tech, options);
  }
  size_t macro_seeded_ios = 0;  // restart-seed IOs kept before macro planning
  if (macro_active) {
    // A restart seed's IOs (same die only) are kept as the regular flow keeps
    // them, and before macro planning: the macro frame's identity includes
    // every IO, so a reassigned IO would discard a reusable frame.
    std::unordered_set<std::string> seeded_ios;
    if (options.restart_seed && v.fp.die == options.restart_seed->die) {
      std::map<std::string, const ph::Terminal*> old;
      for (const auto& t : options.restart_seed->terminals) {
        old.emplace(t.name, &t);
      }
      for (auto& t : v.fp.terminals) {
        const auto it = old.find(t.name);
        if (it != old.end() && t.status != Status::FIXED && t.status != Status::LOCKED && !imported_pos.contains(t.name)) {
          t.x = it->second->x;
          t.y = it->second->y;
          if (seed_layers) {
            set_auto_terminal_shape(t, v.fp.die, tech, *seed_layers);
          }
          seeded_ios.insert(t.name);
        }
      }
      macro_seeded_ios = seeded_ios.size();
    }
    make_arrays(v, tech);
    // Cold automatic IO assignment uses the same first GP as the regular flow.
    // Warm floorplan/cache/seed IOs are already placed and avoid this prototype call.
    if (std::any_of(v.fp.terminals.begin(), v.fp.terminals.end(),
                    [&](const auto& t) { return t.status != Status::FIXED && !imported_pos.contains(t.name) && !seeded_ios.contains(t.name); })) {
      if (options.freeze_eco_exterior) {
        throw std::runtime_error("the ECO would need to place new IO");
      }
      dp::Options prototype;
      prototype.seed = options.seed;
      prototype.max_iterations = options.iterations;
      prototype.bins_x = prototype.bins_y = options.bins;
      prototype.num_threads = options.threads;
      prototype.target_density = options.density;
      prototype.add_fillers = false;
      prototype.legalize = prototype.detailed_place = prototype.macro_only_legalize = false;
      dreamplace(v.design, prototype);
      capture(v, tech, false);
      std::vector<Status> statuses;
      for (auto& t : v.fp.terminals) {
        statuses.push_back(t.status);
        if (imported_pos.contains(t.name) || seeded_ios.contains(t.name)) {
          t.status = Status::FIXED;
        }
      }
      assign_io(v, tech, options);
      for (size_t i = 0; i < statuses.size(); ++i) {
        v.fp.terminals[i].status = statuses[i];
      }
      make_arrays(v, tech);
    }
    Options resolved = options;
    resolved.macro_parameters = macro_parameters(options, tech);
    std::map<std::string, const mp::Hierarchy::Instance*> origin;
    for (const auto& i : hierarchy->hierarchy.instances) {
      origin[i.name] = &i;
    }
    for (const auto& c : v.cells) {
      const auto& m = tech.macros.at(c.macro);
      const auto dot = c.name.rfind('.');
      std::string parent = dot == std::string::npos ? std::string{} : c.name.substr(0, dot);
      bool stable = true;
      if (auto it = origin.find(c.name); it != origin.end()) {
        parent = it->second->parent;
        stable = it->second->stable;
      }
      unsigned mask = 1;
      if (m.symmetry_y) {
        mask |= 1U << unsigned(dp::Orientation::FN);
      }
      if (m.symmetry_x) {
        mask |= 1U << unsigned(dp::Orientation::FS);
      }
      if (m.symmetry_x && m.symmetry_y) {
        mask |= 1U << unsigned(dp::Orientation::S);
      }
      macro_report_info.push_back({c.name, parent, c.macro, ph::hard_macro(m), hierarchy->sequential_masters.contains(c.macro), false, stable, mask});
    }
    for (const auto& t : v.fp.terminals) {
      macro_report_info.push_back({"@io:" + t.name, {}, {}, false, false, true});
    }
    std::string identity = env + ":" + mp::parameter_key(resolved.macro_parameters) + ":" + mp::fingerprint(v.design, macro_report_info);
    if (options.macro_topology) {
      identity += ":" + mp::topology_key(*options.macro_topology);
    }
    for (const auto& t : v.fp.terminals) {
      identity += std::format(":{}:{},{}", t.name, t.x, t.y);
    }
    require_single_row_cell_legalization(v.design, "macro placement");
    macro_run = place_macros(v.design, macro_report_info, *hierarchy, resolved, identity);
    macro_solved = !macro_run->cache_hit;
    const bool track_moved = align_macro_geometry(v, tech, v.design, true, false, options.legroute);
    macro_report_design = v.design;
    for (size_t i = 0; i < v.cells.size(); ++i) {
      if (macro_report_info[i].macro) {
        auto& c = v.cells[i];
        c.place.x = std::llround(v.design.node_x[i]);
        c.place.y = std::llround(v.design.node_y[i]);
        if (!tech.macros.at(c.macro).klass.starts_with("CORE") && !v.design.node_orientation.empty()) {
          c.place.orientation = physical_orientation(v.design.node_orientation[i]);
        }
        c.place.orientation = physical_orientation(v.design.node_orientation.empty() ? dp::Orientation::N : v.design.node_orientation[i]);
        c.place.status = Status::FIXED;
      }
    }
    capture(v, tech, macro_solved);
    if (track_moved) {
      dp::Options rows;
      rows.max_iterations = 0;
      rows.add_fillers = false;
      rows.bins_x = rows.bins_y = options.bins;
      rows.num_threads = options.threads;
      const auto repaired = dreamplace(v.design, rows);
      macro_run->result.placement.alignment.cell_legalization_seconds += repaired.alignment.cell_legalization_seconds;
      macro_run->result.placement.detailed_placement_seconds += repaired.detailed_placement_seconds;
      capture(v, tech, true);
    }
  }
  // Square proxy macros are packed first and become obstacles for DREAMPlace.
  // Their exact square dimensions need not be a multiple of the standard site.
  // Memories the user placed in the page stay where they put them (fixed); only the others are planned by the floorplan stage.
  const auto user_macro_moves = options.gui ? options.gui->macro_moves() : std::map<std::string, std::array<double, 4>>{};
  std::vector<Cell*> macros;
  for (auto& c : v.cells) {
    // The floorplan stage plans MOVABLE macros (centroid_candidates ignores fixed ones, so packing the memories first left it
    // nothing to plan: the "fp plan" ran as a plain cell GP and no memory ever moved). With it active they stay movable here;
    // global placement moves them with their hierarchy copy and the macro stage legalizes them like any LEF macro.
    const bool memory = memories.contains(c.node.get_debug_nid());
    // A macro the user placed (any hard macro, whatever stage would otherwise plan it) is packed here, held at that pose.
    if ((user_macro_moves.contains(c.name) && (memory || ph::hard_macro(tech.macros.at(c.macro)))) || (memory && !macro_active && !v.centroids)) {
      macros.push_back(&c);
    }
  }
  std::sort(macros.begin(), macros.end(),
            [](const auto* a, const auto* b) { return a->place.width != b->place.width ? a->place.width > b->place.width : a->name < b->name; });
  std::vector<Cell*> user_placed;  // memory proxies the user put somewhere: placed at the nearest legal spot below
  std::unordered_set<Cell*> packed_memories;
  // Only a FIXED/LOCKED cell that is not a soft block can ever block a proxy, so scan those, not every cell:
  // the packing tries every row x site position per proxy, and a full-design scan per position (two string-keyed
  // macro lookups each) was ~1e10 operations on a 100k-cell core, before global placement could draw a frame.
  struct Pack_obstacle {
    const Cell* cell;
    int64_t sx, sy;
  };
  std::vector<Pack_obstacle> pack_obstacles;
  const auto add_pack_obstacle = [&](const Cell& c) {
    if (ph::soft_block(tech.macros.at(c.macro))) {
      return;  // a soft block may overlap macros
    }
    // Body spacing: the halo against cells, max(channel, both halos) against another macro.
    const bool standard = tech.macros.at(c.macro).klass.starts_with("CORE");
    pack_obstacles.push_back({&c, standard ? v.halo_x : std::max(v.channel_x, 2 * v.halo_x), standard ? v.halo_y : std::max(v.channel_y, 2 * v.halo_y)});
  };
  for (const auto& c : v.cells) {
    if (c.place.status == Status::FIXED || c.place.status == Status::LOCKED) {
      add_pack_obstacle(c);
    }
  }
  // A memory proxy the user dragged or aligned in the page goes to the legal spot NEAREST to where it was put
  // (same rule as the packing: halo against cells, channel against another macro), so a drop that breaks the spacing moves
  // a little instead of failing the run. They become obstacles for the rest, which is packed around them. The session
  // replays these positions from its action trace on every restart.
  if (options.gui && !v.fp.rows.empty()) {
    const auto moved = options.gui->macro_moves();
    const auto& row0 = v.fp.rows.front();
    std::vector<Cell*> by_recency;
    for (auto* macro : macros) {
      if (moved.contains(macro->name) && macro->place.status != Status::LOCKED) {  // the user's pose overrides an input FIXED one
        by_recency.push_back(macro);
      }
    }
    std::sort(by_recency.begin(), by_recency.end(), [&](const auto* a, const auto* b) { return moved.at(a->name)[2] > moved.at(b->name)[2]; });
    for (auto* macro : by_recency) {
      const auto it = moved.find(macro->name);
      const int64_t x0 = row0.x + v.halo_x, x1 = row0.x + row0.count * sw - macro->place.width - v.halo_x;
      const int64_t y0 = row0.y + v.halo_y, y1 = v.fp.rows.back().y + rh - macro->place.height - v.halo_y;
      if (x1 < x0 || y1 < y0) {
        continue;
      }
      const auto snap = [&](double want, int64_t lo, int64_t hi, int64_t origin, int64_t step) {
        return std::clamp<int64_t>(origin + std::llround((want - double(origin)) / double(step)) * step, lo, hi);
      };
      const int64_t tx = snap(it->second[0], x0, x1, row0.x, sw), ty = snap(it->second[1], y0, y1, row0.y, rh);
      std::vector<Macro_origin_box> obstacles;
      for (const auto& o : pack_obstacles) {
        if (o.cell != macro) {
          const auto& p = o.cell->place;
          obstacles.push_back({p.x - o.sx - macro->place.width + 1, p.y - o.sy - macro->place.height + 1, p.x + p.width + o.sx - 1, p.y + p.height + o.sy - 1});
        }
      }
      const auto slot = nearest_free_slot(tx, ty, sw, rh, {x0, y0, x1, y1}, std::move(obstacles));
      if (!slot) {
        continue;  // no legal spot near the drop: the macro stays for the normal packing below
      }
      const auto [bx, by] = *slot;
      // The requested mirror or turn, when the master can take it: a virtual memory proxy is synthetic, so any of them
      // (macro_move accepts only orientations that keep the axes, and the proxy is square).
      const auto wanted = static_cast<Orientation>(int(it->second[3]));
      const auto& master = tech.macros.at(macro->macro);
      macro->place.x = bx;
      macro->place.y = by;
      macro->place.orientation = (master.virtual_proxy && !ph::swaps_axes(wanted)) || ph::orientation_allowed(master, wanted) ? wanted : Orientation::N;
      macro->place.status = Status::FIXED;  // an obstacle for the proxies packed below ...
      add_pack_obstacle(*macro);
      user_placed.push_back(macro);
    }
  }
  for (auto* macro : macros) {
    if (macro->place.status == Status::FIXED || macro->place.status == Status::LOCKED
        || !memories.contains(macro->node.get_debug_nid())) {  // a LEF macro with no legal pose near the drop: the placer's
      continue;
    }
    bool found = false;
    const auto& first = v.fp.rows.front();
    for (int64_t y = first.y + v.halo_y; !found && y + macro->place.height + v.halo_y <= v.fp.rows.back().y + rh; y += rh) {
      for (int64_t x = first.x + v.halo_x; !found && x + macro->place.width + v.halo_x <= first.x + first.count * sw;) {
        auto next = x;
        for (const auto& o : pack_obstacles) {
          const auto& c = *o.cell;
          const auto right = c.place.x + c.place.width + o.sx;
          if (&c != macro && x < right && x + macro->place.width + o.sx > c.place.x && y < c.place.y + c.place.height + o.sy
              && y + macro->place.height + o.sy > c.place.y) {
            next = right;
            break;
          }
        }
        if (next == x) {
          macro->place.x = x;
          macro->place.y = y;
          macro->place.orientation = Orientation::N;
          macro->place.status = Status::FIXED;
          packed_memories.insert(macro);
          add_pack_obstacle(*macro);  // later proxies keep their distance from this one
          found = true;
        } else {
          // Every intervening site overlaps this same obstacle.
          x += (1 + (next - x - 1) / sw) * sw;
        }
      }
    }
    if (!found) {
      // A site-grid seed can miss a gap that fits on the routing lattice.
      // Let the track legalizer place this proxy along with the seeded ones.
      packed_memories.insert(macro);
    }
  }
  // ... and, like every packed proxy, legalized to the routing tracks below (an arbitrary drop position misses them).
  packed_memories.insert(user_placed.begin(), user_placed.end());
  if (!packed_memories.empty()) {
    std::vector<ph::Component> frame;
    std::vector<Cell*> owners;
    bool complete_macro_frame = true;
    for (auto& c : v.cells) {
      // The packed proxies move; fixed geometry is their obstacle. A movable
      // LEF macro (a generated SRAM macro) is neither: global placement places it later
      // and aligns it like any macro, so it must not be validated here as if
      // fixed at its unplaced origin.
      if (!packed_memories.contains(&c) && c.place.status != Status::FIXED && c.place.status != Status::LOCKED) {
        // Opening optional IO space before other macros are packed can leave them no legal position.
        if (ph::hard_macro(tech.macros.at(c.macro))) {
          complete_macro_frame = false;
        }
        continue;
      }
      auto p = c.place;
      p.status = packed_memories.contains(&c) ? Status::PLACED : Status::FIXED;
      frame.push_back({c.name, c.macro, p});
      owners.push_back(&c);
    }
    // These newly packed proxies have no user-fixed origin yet. Correct their
    // routing phase before they become obstacles for standard-cell packing.
    const auto pdn = macro_pdn_alignment(v, tech);
    bool aligned = false;
    legalize_macro_tracks(tech, v.fp, frame, v.halo_x, v.halo_y, true, v.channel_x, v.channel_y, pdn ? &*pdn : nullptr, &aligned, complete_macro_frame,
                          &v.off_track_macros);
    if (pdn) {
      ++v.pdn_alignments;
      v.pdn_fallbacks += !aligned;
    }
    for (size_t i = 0; i < frame.size(); ++i) {
      if (packed_memories.contains(owners[i])) {
        owners[i]->place.x = frame[i].place.x;
        owners[i]->place.y = frame[i].place.y;
        owners[i]->place.status = Status::FIXED;
      }
    }
  }
  std::sort(v.cells.begin(), v.cells.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
  // The hash of every block matters only to a placement cache that exists; without one only the number of blocks is read.
  const auto hashes = [&] {
    if (!cache_path.empty()) {
      return block_hashes(v);
    }
    std::map<std::string, uint64_t> blocks;
    for (const auto& c : v.cells) {
      blocks.emplace(c.block, 0);
    }
    return blocks;
  }();
  // H2D already legalized the complete cell frame after changing the macro
  // topology. Old block anchors must not overwrite that solved placement.
  // Experimental FP targets are not persisted by the placement cache yet.
  frame_step.end();
  const auto stage_category = options.completed_stage == Placement_stage::macro ? "macro_plan" : "final_plan";
  if (!options.fp_place && options.chunk_manifest.empty()) {
    flow_trace::stage(stage_category);  // the floorplan GP, when it runs, stays in fp_plan (below)
  }
  std::optional<flow_trace::Step> cache_step;
  if (!macro_solved && !options.fp_place) {
    cache_step.emplace("gp_cache.lookup");
  }
  auto cache = (macro_solved || options.fp_place) ? CacheInfo{0, hashes.size(), false} : restore_cache(v, tech, cache_path, env, hashes);
  cache_step.reset();
  if (options.restart_seed) {
    // This is an initial guess after resynthesis, not an ECO lock. In
    // particular, never copy the old status or create position boxes. A fresh
    // H2D solve already legalized the complete cell frame and is kept as the
    // final placement below; like the placement cache, the seed must not
    // overwrite it (old coordinates under H2D's row orientations are illegal).
    // A macro solve keeps the seed's IOs it took before planning.
    size_t reused_cells = 0, reused_macros = 0, new_cells = 0, reused_ios = macro_solved ? macro_seeded_ios : 0;
    if (!macro_solved) {
      std::map<std::string, Ann_place> positions;
      for (const auto& c : options.restart_seed->components) {
        positions.emplace(c.name, c.place);
      }
      if (options.gui) {  // The edit mode's legal placement supersedes the seed captured before it
        for (const auto& [name, p] : options.gui->placement_override()) {
          if (const auto it = positions.find(name); it != positions.end()) {
            it->second.x = p[0];
            it->second.y = p[1];
            it->second.orientation = static_cast<Ann_place::Orientation>(p[2]);
          }
        }
      }
      for (auto& c : v.cells) {
        const auto old = positions.find(c.name);
        if (c.place.status == Status::FIXED || c.place.status == Status::LOCKED) {
          continue;
        }
        if (old != positions.end()) {
          c.place.x = old->second.x;
          c.place.y = old->second.y;
          ++reused_cells;
          reused_macros += !tech.macros.at(c.macro).klass.starts_with("CORE");
        } else {
          ++new_cells;
        }
      }
      // A resynthesis restart can resize the generated die: old edge coordinates may now be interior. A pin that was
      // on an old die edge moves to the same edge of the new die at the same relative position, so the restart keeps
      // the assignment the first solve made (the fresh perimeter seeds put every input left, every output right).
      const auto& old_die = options.restart_seed->die;
      const auto project = [&](const ph::Terminal& old) -> std::optional<std::pair<int64_t, int64_t>> {
        if (v.fp.die == old_die) {
          return std::pair{old.x, old.y};
        }
        const auto& die = v.fp.die;
        if (old_die.empty() || die.empty()) {
          return std::nullopt;
        }
        const double ow = old_die.xh - old_die.xl, oh = old_die.yh - old_die.yl;
        const double sx = (old.x - old_die.xl) / ow, sy = (old.y - old_die.yl) / oh;
        const auto x = [&](double f) { return std::llround(die.xl + std::clamp(f, 0.0, 1.0) * (die.xh - die.xl)); };
        const auto y = [&](double f) { return std::llround(die.yl + std::clamp(f, 0.0, 1.0) * (die.yh - die.yl)); };
        if (old.x == old_die.xl || old.x == old_die.xh) {
          return std::pair{int64_t(old.x == old_die.xl ? die.xl : die.xh), y(sy)};
        }
        if (old.y == old_die.yl || old.y == old_die.yh) {
          return std::pair{x(sx), int64_t(old.y == old_die.yl ? die.yl : die.yh)};
        }
        return std::nullopt;  // an inset or interior pin keeps the fresh seed
      };
      std::vector<std::optional<std::pair<int64_t, int64_t>>> projected(v.fp.terminals.size());
      for (size_t i = 0; i < v.fp.terminals.size(); ++i) {
        const auto& terminal = v.fp.terminals[i];
        for (const auto& old : options.restart_seed->terminals) {
          if (terminal.name == old.name && terminal.status != Status::FIXED && terminal.status != Status::LOCKED && !imported_pos.contains(terminal.name)) {
            projected[i] = project(old);
            break;
          }
        }
      }
      // Two pins projected onto one point would stack: then the fresh seeds stay for all of them.
      std::set<std::pair<int64_t, int64_t>> taken;
      for (size_t i = 0; i < v.fp.terminals.size(); ++i) {
        if (projected[i] && !taken.insert(*projected[i]).second) {
          std::ranges::fill(projected, std::nullopt);
          break;
        }
      }
      for (size_t i = 0; i < v.fp.terminals.size(); ++i) {
        if (projected[i]) {
          v.fp.terminals[i].x = projected[i]->first;
          v.fp.terminals[i].y = projected[i]->second;
          if (seed_layers && !imported_pos.contains(v.fp.terminals[i].name)) {
            set_auto_terminal_shape(v.fp.terminals[i], v.fp.die, tech, *seed_layers);
          }
          ++reused_ios;
        }
      }
    }
    fs::create_directories(options.output_dir);
    std::ofstream report(options.output_dir + "/restart_seed.json");
    report << std::format(
        R"({{"coordinates_only":true,"superseded_by_macro_solve":{},"kept_core":{},"reused_movable_cells":{},"reused_movable_macros":{},"new_movable_cells":{},"reused_ios":{}}})",
        macro_solved, keep_floorplan && v.fp.die == options.restart_seed->die, reused_cells, reused_macros, new_cells, reused_ios)
           << '\n';
    if (!report) {
      throw std::runtime_error("cannot write placement restart seed report");
    }
  }
  make_arrays(v, tech);
  if (unplaced_ties) {
    // The other cells have the places that the groups were made for. The new tie cells go between their loads before anything measures wires.
    localize_tie_sites(v, tech, options.technology().cells, options.preserve_imported_ties, true);
  }
  // A resized seed preserves edge order, but scaling an old pin coordinate
  // does not preserve its track or layer. Use the new perimeter slots before
  // timing, clock planning and routing consume the frame. A macro solve has
  // already assigned its own pins.
  const bool resized_seed = options.restart_seed && !macro_solved && !options.restart_seed->die.empty() && v.fp.die != options.restart_seed->die;
  if (resized_seed || (!options.io_layers.empty() && options.restart_seed)
      || (chunk_stage && (chunk_export || tile_io || options.io_spread || !options.io_layers.empty()) && !options.previous && !options.restart_seed
          && !cache.reused)) {
    std::vector<Status> original;
    for (auto& terminal : v.fp.terminals) {
      original.push_back(terminal.status);
      if (imported_pos.contains(terminal.name) || terminal.status == Status::LOCKED) {
        terminal.status = Status::FIXED;
      }
    }
    assign_io(v, tech, options, true);
    for (size_t i = 0; i < original.size(); ++i) {
      v.fp.terminals[i].status = original[i];
    }
    make_arrays(v, tech);
  }
  if (!options.chunk_manifest.empty() || tile_io) {
    // The planner, worker cut nets, and stitched DEF must see the same IO
    // locations. Only fixed components have a final pose at plan export.
    auto pin_frame = v.fp;
    pin_frame.components.clear();
    for (const auto& c : v.cells) {
      if (c.place.status == Status::FIXED || c.place.status == Status::LOCKED) {
        pin_frame.components.push_back({c.name, c.macro, c.place});
      }
    }
    const bool prepared = prepare_handoff_pins(tech, pin_frame, options);
    if (chunk_export || tile_io) {
      shape_io_perimeter_pins(pin_frame, &tech);
    }
    if (prepared || chunk_export || tile_io) {
      v.fp.terminals = std::move(pin_frame.terminals);
      make_arrays(v, tech);
    }
  }
  std::optional<Chunk_macro_plan> macro_plan;
  const bool chunk_seeded = chunk_stage && plan_color_chunks(v, options, hint_scopes, hint_design, tech, cache.reused != 0, result, macro_plan);
  // Choose the cold control budget before the IO prototype or GP runs.
  // Use the whole design here, even if a bank occupies a single small home.
  // Tracing is read-only. The IO prototype must never see GP pair anchors.
  if (probe_source && options.learn && options.learn->macro_comparison && options.macro_affinity.enabled && v.cells.size() >= Learn_phase::large_frame) {
    const auto affinity = trace_macro_affinity(v, options);
    if (options.learn->deepen(v.cells.size(), affinity.macros, affinity.pairs.size())) {
      limit_probe(*automatic_options, *probe_source, options.learn->iterations);
    }
  }
  // Keep the chosen interface fixed through GP, including the terminal metal
  // and direction. Restore its original mobility at the normal handoff.
  std::map<std::string, Status> learned_pin_status;
  if (learned) {
    for (const auto& pin : learned->terminals) {
      const auto it = v.terminal.find(pin.name);
      if (it == v.terminal.end()) {
        continue;
      }
      const auto i = it->second;
      auto& t = v.fp.terminals[i];
      if (t.status != Status::FIXED && t.status != Status::LOCKED && t.direction == pin.direction) {
        learned_pin_status.emplace(t.name, t.status);
        t.x = pin.x;
        t.y = pin.y;
        t.orientation = pin.orientation;
        t.shapes = pin.shapes;
        t.status = Status::FIXED;
        v.design.node_x[v.terminal_begin + i] = t.x;
        v.design.node_y[v.terminal_begin + i] = t.y;
      }
    }
  }
  // The solve that places the pins has nothing to do for a start that comes with them, nor for a quick solve inside fixed ones.
  const bool settled_io = (learned || options.quick) && std::ranges::none_of(v.fp.terminals, movable_io);
  const bool movable_bank = seed_macro && options.macro_replay_poses && options.macro_seed == "bank-movable";
  const bool seeded_macros = seed_macro && !options.fp_place && install_macro_seed(v, tech, options, hint_design, movable_bank);
  result.kept_macros = seeded_macros && options.macro_replay_last;
  const auto hint_objects = [&] {
    std::vector<Hint_object> objects;
    objects.reserve(v.cells.size());
    for (const auto& c : v.cells) {
      const auto& m = tech.macros.at(c.macro);
      objects.push_back({c.name, c.macro, m.symmetry_x, m.symmetry_y});
      if (!m.klass.starts_with("BLOCK")) {
        continue;
      }
      for (const auto& [name, pin] : m.pins) {
        if (pin.shapes.empty() || pin.use == "POWER" || pin.use == "GROUND") {
          continue;
        }
        objects.back().signal_pin_centers.emplace(name, placement_pin_offset(m, name, Orientation::N, tech.dbu));
      }
    }
    return objects;
  };
  // The same bound hint object is read by the native pull callback. Commands
  // replace its contents on this placement thread, after binding a complete
  // trial record set against the published geometry.
  const auto gui_intent = [&](const dp::Options& params) -> gui::Intent_provider {
    if (!options.gui || hint_scopes.empty() || params.magnet.enabled || !placement_hints) {
      return {};
    }
    return [&](const std::string& records, const gui::Frame& frame, bool apply) {
      auto bundle = std::make_shared<const metadata::Bundle>(records);
      Placement_hints trial(bundle, hint_design, hint_scopes, hint_objects(), tech.dbu);
      auto physical = v.design;
      if (frame.x.size() < physical.node_x.size() || frame.y.size() < physical.node_y.size()) {
        throw std::runtime_error("hint scene changed");
      }
      std::copy_n(frame.x.begin(), physical.node_x.size(), physical.node_x.begin());
      std::copy_n(frame.y.begin(), physical.node_y.size(), physical.node_y.begin());
      auto report = trial.preview(physical);
      if (apply) {
        *placement_hints = std::move(trial);
        // Intent edits run at a gate. Recompile the design before the solver or its native owner takes a copy.
        centroid_stage->reload(placement_hints->centroids());
        if (centroid_stage->view) {
          v.design.cohesion_groups = centroid_stage->groups(v.design);
        }
      }
      return metadata::canonical(report);
    };
  };
  const auto hint_input = [&]() -> std::shared_ptr<const metadata::Bundle> {
    if (options.gui) {
      return std::make_shared<const metadata::Bundle>(options.gui->intent());
    }
    return options.metadata;
  };
  dp::Options control;
  control.seed = options.seed;
  control.max_iterations = result.kept_macros ? 0 : options.iterations;  // the final stage places the cells
  control.centroid_weight = v.centroids ? .25 : 0;
  const bool trace_macro_poses = options.completed_stage == Placement_stage::macro && diag::enabled("macro-poses");
  const auto trace_macros = [&](const dp::Design& physical, std::string_view stage) {
    if (!trace_macro_poses) {
      return;
    }
    for (size_t i = 0; i < v.cells.size() && i < physical.node_macro.size(); ++i) {
      if (physical.node_macro[i]) {
        diag::info("pass.place", "macro-poses", "progress")
            .msg("macro-pose {} {} {} {} {}", options.output_dir, stage, v.cells[i].name.view(), std::llround(physical.node_x[i]),
                 std::llround(physical.node_y[i]))
            .emit();
      }
    }
  };
  // Fail early only where the final track check will run; timing seeds and
  // retained placements do not certify legality.
  if (options.full && !options.timing_seed && !options.retain_placement && !options.analyze_colors_only) {
    align_macro_geometry(v, tech, v.design, false, false);
  }
  // macro.anchor target runs (macro_anchor.cpp) reuse this chain on a design copy; only their late refreshes run
  // the (slow) dead-space collapse.
  bool anchor_skip_dead_space = false;
  std::function<bool(dp::Design&)> anchor_final_override;  // macro.anchor.final_targets (final hard pass)
  control.after_macro_legalize = [&](dp::Design& physical) {
    if (physical.node_legalize_fixed.empty() && anchor_final_override && anchor_final_override(physical)) {
      return;  // the last anchor targets already ran this chain
    }
    trace_macros(physical, "legal");
    if (!macro_plan) {
      snap_macros_to_core_edges(v, tech, physical);
    }
    trace_macros(physical, "snap");
    if (!macro_plan && options.macro_dead_space && options.macro_dead_space->collapse && !anchor_skip_dead_space) {
      collapse_macro_dead_space(v, tech, physical, *options.macro_dead_space, static_cast<int>(options.threads));
    }
    align_macro_geometry(v, tech, physical, true, false, options.legroute);
    trace_macros(physical, "pin_access");
  };
  control.bins_x = control.bins_y = options.bins;
  control.num_threads = options.threads;
  control.dynamic_bins = options.dynamic_bins;
  if (options.auto_bins && !options.dynamic_bins && v.fp.rows.size() >= 2 && options.bins > 0) {
    // grid.density_mode=auto: the fixed grid unless its bin is taller than 8 rows, where clumps of small cells hide inside
    // one bin. Then the grid is sized from the movable area, as in dynamic mode.
    const double row = double(std::abs(v.fp.rows[1].y - v.fp.rows[0].y));
    const double side = std::max(double(v.fp.die.xh - v.fp.die.xl), double(v.fp.die.yh - v.fp.die.yl));
    control.dynamic_bins = row > 0 && side / options.bins > 8 * row;
  }
  control.bin_max = options.bin_max;
  control.auxiliary_bins = auxiliary_route_bins(options);
  control.local_density_weight = options.local_density_weight;
  control.local_density_target = options.local_density_target;
  control.timing_spread_weight = options.timing_spread_weight;
  control.local_density_bins = options.local_density_bins;
  control.local_density_range = options.local_density_range;
  control.cell_repulsion_weight = options.cell_repulsion_weight;
  control.cell_repulsion_reach = options.cell_repulsion_reach;
  control.cell_repulsion_overflow = options.cell_repulsion_start;
  if (options.local_density_reach > 0 && options.local_density_weight > 0 && v.design.num_movable > 0) {
    // A reach of about one or two cells, whatever the technology: the local grid pitch is the die over
    // local_density_bins, so a range in pitches is a different number of cells on every die.
    double side = 0;
    int count = 0;
    for (int i = 0; i < v.design.num_movable; ++i) {
      if (i < int(v.design.node_macro.size()) && v.design.node_macro[i]) {
        continue;
      }
      side += std::sqrt(v.design.node_size_x[i] * v.design.node_size_y[i]);
      ++count;
    }
    const auto& l = v.design.layout;
    const double pitch = std::max(l.xh - l.xl, 1e-9) / std::max(1, options.local_density_bins);
    if (count > 0) {
      control.local_density_range = std::clamp(options.local_density_reach * side / count / pitch, .5, 32.);
    }
  }
  control.local_density_jitter = options.local_density_jitter;
  control.macro_cell_density_reach = options.macro_cell_density_reach;
  control.macro_cell_density_weight
      = std::any_of(v.design.node_macro.begin(), v.design.node_macro.begin() + v.design.num_movable, [](auto macro) { return macro != 0; })
            ? options.macro_cell_density_weight
            : 0;
  control.macro_density_pull_weight
      = std::any_of(v.design.node_macro.begin(), v.design.node_macro.begin() + v.design.num_movable, [](auto macro) { return macro != 0; })
            ? options.macro_density_pull_weight
            : 0;
  control.macro_density_pull_range = options.macro_density_pull_range;
  control.target_density = options.density;
  control.stop_overflow = options.stop_overflow;
  control.initial_density_weight = options.initial_density_weight;
  control.density_weight_seed = options.density_weight_seed;
  // Internal density particles never consume legal sites or
  // escape to the physical graph/DEF. The supplied outline stays authoritative.
  control.add_fillers = options.virtual_fillers;
  // Use the same particle limit as the chunk workers. The solver scales the
  // particles to retain the density charge when a large macro mostly enlarges
  // the outline rather than increasing the number of actual cells.
  // The native solver validates this grid later, so bound the product here.
  const auto filler_bins = std::min(options.bins, 1024);
  control.filler_max_count
      = options.virtual_filler_max_count > 0 ? options.virtual_filler_max_count : std::max(v.design.num_movable, 4 * filler_bins * filler_bins);
  // The solver may refine this grid. Its particles must still cover it: coarser ones make room for the cells so late
  // that the wires of a nearly empty core doubled in the meantime.
  control.filler_min_per_bin = options.virtual_filler_max_count > 0 ? 0 : 1;
  control.filler_area_fraction = options.virtual_filler_fraction;
  control.filler_cell_scale = options.virtual_filler_cell_scale;
  control.filler_bin_fraction = options.virtual_filler_bin_fraction;
  control.density_upper_bound = options.density_upper_bound;
  control.min_iterations = options.min_iterations;
  control.post_density_factor = options.post_density_factor;
  control.convergence_tolerance = options.convergence_tolerance;
  control.detailed_iterations = options.detailed_iterations;
  control.fixed_macro_overlap_weight = options.fixed_macro_overlap_weight;
  control.wirelength_gamma_end = options.wirelength_gamma_end;
  control.wirelength_gamma_start = options.warm_refinement ? options.wirelength_gamma_end : 1;
  control.cohesion_weight = options.cohesion / tech.dbu;
  // The default alignment ramp only applies when movable macros can pair.
  // Cell-only/fixed-macro runs must not wait for an inactive macro ramp.
  bool has_alignment_pair = false;
  std::set<int> alignment_classes;
  for (int i = 0; i < v.design.num_movable; ++i) {
    if (!v.design.node_macro.empty() && v.design.node_macro[i] && !v.design.node_align_class.empty() && v.design.node_align_class[i] >= 0
        && !alignment_classes.insert(v.design.node_align_class[i]).second) {
      has_alignment_pair = true;
      break;
    }
  }
  control.macro_align_weight = (has_alignment_pair || options.macro_magnet.enabled) ? options.macro_align_weight : 0;
  control.macro_align_sigma = options.macro_align_sigma;
  control.macro_align_start = options.macro_align_start;
  control.macro_align_full = options.macro_align_full;
  control.macro_align_overlap_boost = options.macro_align_overlap_boost;
  control.macro_align_nearest = options.macro_align_nearest;
  control.macro_align_global = options.macro_align_global;
  control.magnet = options.macro_magnet;
  if (options.macro_magnet.enabled) {
    control.macro_merge_check = [&, check = make_rigid_macro_track_checker(tech, v.fp)](const std::vector<dp::MagnetMacroFrame>& members) mutable {
      std::vector<ph::Component> proposal;
      proposal.reserve(members.size());
      for (const auto& member : members) {
        const auto& c = v.cells.at(member.source);
        auto place = c.place;
        place.x = std::llround(member.x);
        place.y = std::llround(member.y);
        place.width = std::llround(member.width);
        place.height = std::llround(member.height);
        place.orientation = physical_orientation(member.orientation);
        proposal.push_back({c.name, c.macro, place});
      }
      return check(proposal) ? std::string{} : std::string{"routing_track_phase"};
    };
  }
  control.macro_snap = options.macro_snap;
  control.macro_snap_regular = options.macro_snap && options.macro_snap_mode == "symmetry";
  control.macro_snap_options = options.macro_snap_options;
  control.macro_snap_tolerance = options.macro_snap_tolerance;
  control.macro_snap_weight = options.macro_snap_weight;
  control.automatic_bins = options.automatic_bins;
  control.scale_macro_density = options.scale_macro_density;
  control.exact_macro_density = options.exact_macro_density;
  control.exact_cell_density = options.exact_cell_density;
  control.adaptive_density = options.adaptive_density;
  control.macro_overlap_weight = options.macro_overlap_weight;
  control.macro_jitter = movable_bank || learned || !v.chunk_learned.empty() ? 0 : options.macro_jitter;
  control.schedule_iterations = options.schedule_iterations;
  control.routability = control.improved_routability = options.routability;
  control.route = route_policy(options, options.completed_stage == Placement_stage::macro ? options.macro_route : options.final_route);
  control.route_initialize = initialize_flute_tables;
  if (control.route.model == dp::RouteModel::off) {
    control.routability = control.improved_routability = false;
  }

  control.routability_charge_compensation = options.routability_charge_compensation;
  [&](auto& c) {  // until the DREAMPlace pin carries these options
    if constexpr (requires { c.runaway_plateau_samples; }) {
      c.routability_fixed_charge_level = options.routability_fixed_charge_level;
      c.runaway_plateau_samples = options.runaway_plateau_samples;
    }
  }(control);
  control.routability_macro_weight = options.routability_macro_weight;
  control.routability_macro_range = options.routability_macro_range;
  const bool route_capacity_required
      = options.routability && (control.routability || (options.fp_place && route_policy(options, options.fp_route).model != dp::RouteModel::off));
  {
    const auto [capacity_h, capacity_v] = lef_track_capacity(tech);
    if (route_capacity_required && !(capacity_h > 0 && capacity_v > 0)) {
      throw std::runtime_error("routability requires horizontal and vertical LEF routing pitches");
    }
    // Inactive routing and timing observers keep the native defaults when the
    // LEF cannot supply both directions.
    if (capacity_h > 0 && capacity_v > 0) {
      // the capacity OpenROAD's FastRoute measures against: the layer adjustment withholds a share of every layer
      control.route_capacity_h = capacity_h * (1 - options.route_layer_adjustment);
      control.route_capacity_v = capacity_v * (1 - options.route_layer_adjustment);
    }
    // The pins of dense cells (flop arrays, mux trees) take tracks from the wires, even when their own wires are short.
    control.route_cell_pin_capacity = options.route_pin_capacity < 0 ? lef_pin_capacity(tech, v.design.layout.site_width * v.design.layout.row_height)
                                                                     : options.route_pin_capacity / (double(tech.dbu) * tech.dbu);
  }
  control.legalize = false;
  control.detailed_place = false;
  std::shared_ptr<std::ofstream> progress;
  if (options.snapshots) {
    fs::create_directories(options.output_dir);
    progress = std::make_shared<std::ofstream>(options.output_dir + "/gp_history.jsonl");
    control.progress_observer = [progress, dbu = tech.dbu](const auto& s) {
      auto line = std::format(
          "{{\"iteration\":{},\"overflow\":{},\"raw_overflow\":{},\"hpwl_um\":{},\"density_weight\":{},\"route_overflow\":{},"
          "\"inflation_area_ratio\":{},\"model_density\":{},\"filler_charge_scale\":{},\"macro_overlap_pairs\":{},\"macro_stack_"
          "pairs\":{},\"align_pairs\":{},\"align_residual\":{},\"align_ramp\":{}",
          s.iteration, s.overflow, s.raw_overflow, s.hpwl / dbu, s.density_weight, s.route_overflow, s.inflation_area_ratio, s.model_density,
          s.filler_charge_scale, s.macro_overlaps, s.macro_stacks, s.align_pairs, s.align_residual, s.align_ramp);
      line += std::format(",\"overflow_floor\":{}", s.overflow_floor);
      if constexpr (requires {
                      s.filler_count;
                      s.filler_area;
                      s.filler_size_x;
                      s.filler_size_y;
                    }) {
        line += std::format(
            ",\"filler_count\":{},\"filler_area_um2\":{},\"filler_effective_area_um2\":{},\"filler_size_x_um\":{},\"filler_size_y_"
            "um\":{}",
            s.filler_count, s.filler_area / dbu / dbu, s.filler_area * s.filler_charge_scale / dbu / dbu, s.filler_size_x / dbu, s.filler_size_y / dbu);
      } else {
        // Older pinned placers do not expose per-sample filler statistics.
        // Keep absent measurements distinct from measured zero, while sibling
        // co-development retains all of its richer diagnostic fields.
        line += ",\"filler_count\":null,\"filler_area_um2\":null,\"filler_effective_area_um2\":null,\"filler_size_x_um\":null,"
                "\"filler_size_y_um\":null";
      }
      line += std::format(",\"route_peak_utilization\":{},\"macro_routing_force\":{},\"macro_routing_channels\":{}", s.route_peak_utilization,
                          s.macro_routing_force, s.macro_routing_channels);
      line += std::format(",\"macro_opacity\":{},\"macro_exclusion_scale\":{},\"local_density_weight\":{}", s.macro_opacity, s.macro_exclusion_scale,
                          s.local_density_weight);
      line += std::format(R"(,"magnet_round":{},"magnet_groups":{},"macro_move_max":{},"macro_move_rms":{},"last_instability_iteration":{})", s.magnet_round,
                          s.magnet_groups, s.macro_move_max, s.macro_move_rms, s.last_instability_iteration);
      line += std::format(
          ",\"route_model\":\"{}\",\"route_sampled\":{},\"route_seconds\":{},\"route_bins\":{},\"route_switch_iteration\":{},"
          "\"route_switch_rudy\":{},\"route_switch_rsmt\":{},\"route_probe\":{}",
          dp::route_model_name(s.route_model), s.route_sampled, s.route_seconds, s.route_bins, s.route_switch_iteration, s.route_switch_rudy,
          s.route_switch_rsmt, s.route_probe);
      line += std::format(
          ",\"route_blocked_pins\":{},\"route_unroutable_nets\":{},\"route_calls\":{},\"route_rudy_seconds\":{},\"route_rsmt_"
          "seconds\":{}",
          s.route_blocked_pins, s.route_unroutable_nets, s.route_calls, s.route_rudy_seconds, s.route_rsmt_seconds);
      line += std::format(",\"route_probe_overflow\":{}", s.route_probe_overflow);
      line += std::format(",\"align_force\":{}", s.align_force);
      if (s.centroid_repulsion_weight > 0) {
        line += std::format(",\"centroid_overlap_pairs\":{},\"centroid_max_overlap\":{},\"centroid_repulsion_weight\":{}", s.centroid_overlaps,
                            s.centroid_max_overlap, s.centroid_repulsion_weight);
      }
      *progress << line << "}\n";
      progress->flush();
    };
  }
  std::vector<CentroidSample> centroid_initial, centroid_gp;
  dp::Result metrics, fp_metrics;
  std::optional<dp::MagnetReport> macro_replay;
  std::shared_ptr<dp::detail::MagnetRuntime> macro_replay_motion;
  std::optional<Satlegalize_report> sat_report;
  size_t sat_retained = 0;
  std::optional<dp::FloorplanSnap> fp_snap;
  std::vector<std::pair<int, Pin_adjust_stats>> fp_pin_history, macro_pin_history;
  bool movable_macros = false;
  for (int i = 0; i < v.design.num_movable; ++i) {
    movable_macros |= !v.design.node_macro.empty() && v.design.node_macro[i];
  }
  if (options.macro_magnet.enabled && !movable_macros) {
    throw std::invalid_argument("macro magnet requires movable macros");
  }
  // Taps are inserted by the terminal legalization alone. A call with optimization pending (first placement,
  // timing round, resize/repair trial) is followed by finalize_placement, which inserts the taps in its fresh
  // final solve. It legalizes natively; other non-fresh calls are refused.
  if (options.handoff_taps && !options.timing_seed && !options.retain_placement && options.completed_stage == Placement_stage::final
      && (!options.full || macro_active || (options.previous && !options.optimization_pending))) {
    throw std::invalid_argument("handoff taps require fresh final terminal legalization with fixed macros");
  }
  const bool terminal_active = options.full && !options.optimization_pending && !options.fp_place && options.completed_stage == Placement_stage::final
                               && !options.timing_seed && !options.retain_placement && !options.analyze_colors_only;
  // Optional centroid FP still feeds this macro stage. It must not enable
  // cell legalization or discard the selected GP timing used by resynthesis.
  const bool defer_macro_cells = options.full && !options.macro_legalize_cells && options.completed_stage == Placement_stage::macro && !options.timing_seed
                                 && !options.retain_placement && !options.analyze_colors_only;
  // Soft blocks keep their GP pose; no legalizer packs them into rows. Macro
  // planning must defer cell legalization; the final cell stage (fixed hard
  // macros, terminal legalization) moves them in GP like cells of their area
  // and then legalizes only the standard cells around them.
  // The cells of a trial do not get sites either: its measurements need none, and no later step starts from its rows.
  const bool probe_cells = options.learning_probe && options.completed_stage == Placement_stage::final;
  bool provisional_cells = defer_macro_cells || (!macro_active && (probe_cells || wished_positions(options)));
  if (options.full && !provisional_cells && !options.timing_seed && !options.retain_placement && !options.analyze_colors_only
      && (!terminal_active || options.legroute || movable_macros)
      && std::ranges::any_of(v.cells, [&](const Cell& c) { return ph::soft_block(tech.macros.at(c.macro)); })) {
    throw std::invalid_argument(
        "soft blocks (LEF CLASS BLOCK SOFT) are supported through macro planning with deferred cell legalization "
        "(macro_only / completed_stage=macro, macro_legalize_cells=false) and the staged final cell pass without legroute");
  }
  if (terminal_active && movable_macros) {
    throw std::invalid_argument("terminal legalization requires the final cell stage with fixed macros");
  }
  // While optimization is pending (timing-driven placement, resize, repair follow) only the dedicated
  // refine_regions call refines: it runs once on the timing-driven result, then timing gets a chance to react.
  const bool refine_here = !options.optimization_pending || options.region_refine;
  const bool multiheight = (options.boundarypins.enabled || options.boundarypins.align)
                           && std::ranges::any_of(v.cells, [&](const auto& c) { return is_multirow_core(tech, tech.macros.at(c.macro), v.fp); });
  const bool boundary_active = !multiheight && options.boundarypins.enabled && options.full && !options.fp_place && refine_here
                               && !(options.placement_area_resume && options.legroute) && options.completed_stage == Placement_stage::final
                               && !options.timing_seed && !options.retain_placement && !options.analyze_colors_only;
  const bool refinement_active = boundary_active;
  if (refinement_active && movable_macros) {
    throw std::invalid_argument("final boundary refinement requires fixed macros");
  }
  // Detect multi-row cells even when standard-cell placement is provisional.
  // They get sites from the anchor prepass at the final handoff.
  const bool macro_legalizes_cells = options.full && (macro_active || options.completed_stage == Placement_stage::macro) && !defer_macro_cells
                                     && !options.timing_seed && !options.retain_placement && !options.analyze_colors_only;
  size_t multirow_cells = 0;
  const bool mixed_sites = options.optimization_pending && std::ranges::any_of(v.fp.rows, [&](const auto& row) { return row.site != v.fp.rows.front().site; });
  for (const auto& cell : v.cells) {
    if (cell.locked || cell.place.status == Ann_place::Status::FIXED || cell.place.status == Ann_place::Status::LOCKED) {
      continue;
    }
    const auto& master = tech.macros.at(cell.macro);
    multirow_cells += is_multirow_core(tech, master, v.fp);
    // Native placement only knows the uniform lattice. Let the final terminal
    // legalizer pick a compatible row and pattern phase for a restricted site.
    if (options.optimization_pending && !v.fp.rows.empty() && master.klass.starts_with("CORE") && !master.site.empty()
        && (mixed_sites || master.site != v.fp.rows.front().site)) {
      provisional_cells = true;
    }
  }
  const bool defer_multirow_edits = multirow_cells && (options.route_handoff || options.optimization_pending);
  if (multirow_cells) {
    provisional_cells |= options.optimization_pending;
    const auto refuse = [&](std::string_view what) {
      throw std::invalid_argument(std::format("{} movable multi-row cell(s) need final anchoring: {}", multirow_cells, what));
    };
    if (macro_active) {
      refuse("the macro placement stage is not supported");
    }
    if (macro_legalizes_cells) {
      refuse("defer macro-stage standard-cell legalization with synth.place.macro.legalize_cells=false");
    }
    // Optimization pending: the legalization is deferred to finalize_placement,
    // which packs the multi-row cells.
    if (options.full && !terminal_active && !provisional_cells && !options.timing_seed && !options.retain_placement && !options.analyze_colors_only) {
      refuse("native legalization outside the final stage is not supported");
    }
    if (options.satlegalize) {
      refuse("satlegalize treats multi-height cells as immutable");
    }
    if (options.boundarypins.enabled || options.boundarypins.align) {
      if (!options.automatic_boundary_mesh) {
        refuse("the explicitly selected region mesh (busorder, boundarypins) needs single-row cells");
      }
      livehd::diag::outcome("pass.place", "multirow-refinement", "progress")
          .msg("skipping the boundarypins and busorder mesh: {} movable multi-row cells require anchoring", multirow_cells)
          .emit();
    }
    if (!defer_multirow_edits && (options.previous || !options.changed_cells.empty() || options.legalize_cells)) {
      refuse("ECO legalization is single-row");
    }
    // A changed design would re-place around a cached reference through the
    // same single-row ECO legalization. The cache must never fail a placement
    // a cold run accepts, so these designs place cold: unlocked, every movable
    // cell unflipped (terminal legalization orients it by its row again).
    if (cached_reference && !cache.hit) {
      previous.reset();
      cache = CacheInfo{0, hashes.size(), false};
      for (auto& c : v.cells) {
        c.locked = false;
        if (c.place.status != Ann_place::Status::FIXED && c.place.status != Ann_place::Status::LOCKED) {
          c.place.orientation = Orientation::N;
        }
      }
      make_arrays(v, tech);
    }
  }
  auto* live_session = options.legroute && options.completed_stage == Placement_stage::final && !options.fp_place && !movable_macros && !options.timing_seed
                               && !options.retain_placement && !options.analyze_colors_only
                           ? options.placement_session.get()
                           : nullptr;
  dp::GpCheckpoint session_checkpoint;
  const auto session_identities = [&] {
    std::vector<std::string> names(v.design.node_x.size());
    for (size_t i = 0; i < v.cells.size(); ++i) {
      const auto& cell = v.cells[i];
      // Macro master changes require a new identity; standard cells may resize
      // in place during timing repair while retaining their optimizer particle.
      names[i] = tech.macros.at(cell.macro).klass.starts_with("CORE") ? "cell:" + cell.name
                                                                      : "macro:" + std::to_string(cell.name.size()) + ":" + cell.name + ":" + cell.macro;
    }
    for (size_t i = v.cells.size(); i < v.terminal_begin; ++i) {
      // Replanning can change the decomposition of fixed placement masks.
      // A new strip at the same index must not inherit the previous fixed pose.
      const auto& d = v.design;
      names[i] = std::format("mask:{}:{}:{}:{}:{}", i - v.cells.size(), d.node_x[i], d.node_y[i], d.node_size_x[i], d.node_size_y[i]);
    }
    for (const auto& [name, index] : v.terminal) {
      names[v.terminal_begin + index] = "io:" + name;
    }
    return names;
  };
  std::optional<Busorder> bus_order;
  std::optional<Boundary_pins> boundary_pins;
  std::optional<Region_mesh> final_regions;  // the detail-final region mesh
  // The boundary refinements settle the converged GP placement with more DREAMPlace iterations. They must start
  // from GP's converged density weight: restarted at initial_density_weight, wirelength collapses the spread
  // placement (overflow 5% -> 50%+ within 100 iterations).
  double gp_density_weight = 0;
  // the region mesh's inputs: the fixed macros (not placement masks) and the IO terminals
  const auto region_macros = [&] {
    std::vector<int> macro_indices;
    for (size_t i = 0; i < v.cells.size(); ++i) {
      if (!tech.macros.at(v.cells[i].macro).klass.starts_with("CORE") && !v.cells[i].name.starts_with("__lhd_frame_mask_")) {
        macro_indices.push_back(i);
      }
    }
    return macro_indices;
  };
  const auto region_ios = [&] {
    std::vector<Region_io> ios;
    for (const auto& t : v.fp.terminals) {
      ios.push_back({t.name, double(t.x), double(t.y)});
    }
    return ios;
  };
  // Set once the legroute routing frame is available (below): true when the converged placement has routing
  // overflow, so default (legroute-implied) clean region cuts are worth their wirelength.
  std::function<bool(const dp::Design&)> clean_cuts_probe;
  const auto refine_final_boundaries = [&](dp::Design& physical) {
    auto refine_control = control;
    if (live_session && session_checkpoint) {
      refine_control.checkpoint = session_checkpoint;
    }
    if (gp_density_weight > 0) {
      refine_control.density_weight_seed = gp_density_weight;
    }
    const auto bus_macros = region_macros();
    const auto ios = region_ios();
    std::vector<Bus_bit> identities;
    for (const auto& [driver, sinks] : v.nets) {
      identities.push_back(physical_bus_bit(v, tech, driver, sinks));
    }
    const auto router = [](const std::vector<Busorder_point>& points) {
      const auto tree = steiner_tree(points);
      Busorder_tree segments;
      for (auto [a, b] : tree.edges) {
        segments.emplace_back(tree.points[a], tree.points[b]);
      }
      return segments;
    };
    const auto regions = Region_mesh::build(physical, bus_macros, ios,
                                            region_options_with_tracks(tech, v.fp, options.region, options.legroute_options.route_layers), tech.dbu);
    regions.write(options.output_dir);
    final_regions = regions;
    if (regions.rects.size() < 2) {
      return;  // one rectangle: no region edge to put virtual pins on (bus order is on by default)
    }
    {
      // the real nets' estimated crossing order, before and after the refinement (boundarypins/rsmt_order)
      bus_order.emplace(physical, regions, identities, router, tech.dbu, options.output_dir.empty() ? "" : options.output_dir + "/boundarypins/rsmt_order");
      bus_order->measure_density(refine_control);
      bus_order->observe(physical, "before");
      // pins spaced one 2x2 cell-box apart by default (twice the widest flop): bits stay separable for
      // region-local placement and routing; a crowded edge narrows it
      auto pin_options = options.boundarypins;
      if (pin_options.max_displacement_um == -1) {
        const auto row_site = v.fp.rows.empty() ? tech.sites.end() : tech.sites.find(v.fp.rows.front().site);
        if (row_site == tech.sites.end() || !(row_site->second.height > 0)) {
          throw std::invalid_argument("boundarypins.max_displacement_um=auto requires a positive placement-row height");
        }
        pin_options.max_displacement_um = kBoundaryDisplacementRows * row_site->second.height;
      }
      if (pin_options.pitch_um <= 0) {
        double flop = 0;
        for (const auto& cell : v.cells) {
          const auto& macro = tech.macros.at(cell.macro);
          if (macro.klass.starts_with("CORE") && std::any_of(macro.pins.begin(), macro.pins.end(), [](const auto& p) { return p.second.use == "CLOCK"; })) {
            flop = std::max(flop, macro.width);
          }
        }
        pin_options.pitch_um = 2 * flop;
      }
      if (pin_options.clean_cuts && pin_options.clean_cuts_auto) {
        // Legroute's default clean cuts cost wirelength on placements that route anyway: measure first.
        pin_options.clean_cuts = clean_cuts_probe ? clean_cuts_probe(physical) : true;
      }
      std::vector<std::string> drivers;
      for (const auto& [driver, sinks] : v.nets) {
        drivers.push_back(driver.instance == "PIN" ? driver.pin.str() : driver.instance + "/" + driver.pin);
      }
      boundary_pins.emplace(regions, router, tech.dbu, pin_options, options.output_dir.empty() ? "" : options.output_dir + "/boundarypins", identities,
                            bus_macros, std::move(drivers));
      if (live_session && options.legroute_plan.timing_interval) {
        refine_control.checkpoint_interval = int(options.legroute_plan.timing_interval);
      }
      // The identities (one text per node) are only read by a session.
      boundary_pins->refine(physical, refine_control, live_session, live_session ? session_identities() : std::vector<std::string>{});
      boundary_pins->release_design();  // only the anchors and the report are read from here on
      bus_order->observe(physical, "after_gp");
    }
    if (control.observer) {
      control.observer(physical, dp::PlacementStage::global_placement, control.max_iterations);
    }
  };
  std::optional<Terminal_legalize_report> terminal_report;
  // The selected legroute plan round (the remaining routing overflow goes to qor.json).
  struct Plan_outcome {
    unsigned selected = 0, rounds_run = 0;
    size_t moved_cells = 0;
    Legroute_plan_report report;
    unsigned gate_resumes = 0;  // the gate's GP resumes, their time and the gate's (2.2)
    double gate_gp_seconds = 0, gate_seconds = 0;
    std::string gate_stop, gate_cut;
    std::string short_json;            // the short-of-tracks test and report (B5), one JSON object
    std::string failure_json;          // legroute_failure (B5): did the global router fail, and why
    std::string comfort_failure_json;  // the same test on the comfort (steering) plan, reported only
    double verdict_seconds = 0;        // the real capacity verdict plan's time (0: not run)
  };
  std::optional<Plan_outcome> plan_outcome;
  std::optional<Placement_area_restart> pending_growth;
  std::set<std::string> pressure_cells;
  std::optional<Multirow_report> multirow_report;
  std::vector<ph::Component> handoff_cells;
  std::vector<ph::Row> handoff_rows;
  const bool macro_pin_adjust = options.macro_pin_adjust && movable_macros && !options.previous && !options.timing_seed && !settled_io;
  const bool adjustable_io = v.centroids && options.fp_pin_adjust
                             && std::any_of(v.fp.terminals.begin(), v.fp.terminals.end(), [](const auto& t) { return t.status != Status::FIXED; });
  double io_pitch = 1;
  if ((v.centroids && options.fp_pin_adjust) || macro_pin_adjust) {
    for (const auto& t : v.fp.terminals) {
      for (const auto& shape : t.shapes) {
        const auto& layer = tech.layers.at(shape.layer);
        const double extent = std::max(shape.rect.xh - shape.rect.xl, shape.rect.yh - shape.rect.yl);
        io_pitch = std::max(io_pitch, std::ceil(extent + std::max(layer.pitch_x, layer.pitch_y) * tech.dbu));
      }
    }
    // The adjustment re-places the pins on its own uniform slots: keep the initial assignment's spread.
    if (options.io_spread) {
      io_pitch = std::max(io_pitch, std::ceil(io_spread_dbu(v.fp, ph::signal_track_pitch(tech) * tech.dbu)));
    }
  }
  const auto adjust_pins = [&](dp::Design& d, int iteration, bool initialize, bool macro) {
    // The next stage can freeze these IOs. Keep automatic pins on routing
    // tracks and switch their metal when they move to a perpendicular edge.
    const bool use_tracks = options.route_handoff || !options.io_layers.empty() || chunk_handoff;
    auto& history = macro ? macro_pin_history : fp_pin_history;
    const auto stats = adjust_fp_pins(d, v.fp, v.io_buses, v.io_bits, io_pitch, macro ? options.macro_pin_step : options.fp_pin_step,
                                      macro ? options.macro_pin_improvement : options.fp_pin_improvement, initialize,
                                      options.io_macro_detour ? std::optional{lef_track_capacity(tech)} : std::nullopt,
                                      use_tracks ? available_io_slots(v, tech, options) : std::vector<Io_slot>{}, history.empty());
    const auto stage = macro ? "macro" : "fp";
    const bool first = history.empty();
    history.emplace_back(iteration, stats);
    fs::create_directories(options.output_dir);
    std::ofstream trace(options.output_dir + "/" + stage + "_pins.jsonl", first ? std::ios::trunc : std::ios::app);
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
    json.StartObject();
    json.Key("stage");
    json.String(stage);
    json.Key("iteration");
    json.Int(iteration);
    json.Key("initialize");
    json.Bool(initialize);
    json.Key("moved");
    json.Uint(stats.moved);
    json.Key("reversals");
    json.Uint(stats.reversals);
    json.Key("travel_dbu");
    json.Double(stats.travel);
    json.Key("weighted_hpwl_before_dbu");
    json.Double(stats.before);
    json.Key("weighted_hpwl_after_dbu");
    json.Double(stats.after);
    json.Key("pins");
    json.StartArray();
    for (size_t i = 0; i < v.fp.terminals.size(); ++i) {
      const auto& t = v.fp.terminals[i];
      json.StartObject();
      json.Key("name");
      json.String(t.name.c_str());
      json.Key("bus");
      json.String(v.io_buses[i].c_str());
      json.Key("bit");
      json.Int(v.io_bits[i]);
      json.Key("fixed");
      json.Bool(t.status == Status::FIXED);
      json.Key("x");
      json.Int64(t.x);
      json.Key("y");
      json.Int64(t.y);
      json.EndObject();
    }
    json.EndArray();
    json.EndObject();
    if (!(trace << buffer.GetString() << '\n')) {
      throw std::runtime_error("cannot write IO movement report");
    }
  };
  const auto pin_updater = [&](bool macro) {
    return [&, macro](const dp::Design& snapshot, int iteration) {
      auto adjusted = snapshot;
      adjust_pins(adjusted, iteration, false, macro);
      std::vector<dp::TerminalPosition> updates;
      for (size_t i = v.terminal_begin; i < snapshot.node_x.size(); ++i) {
        if (adjusted.node_x[i] != snapshot.node_x[i] || adjusted.node_y[i] != snapshot.node_y[i]) {
          updates.push_back({static_cast<int>(i), adjusted.node_x[i], adjusted.node_y[i]});
        }
      }
      return updates;
    };
  };
  std::vector<dp::FloorplanCircle> fp_before;
  std::vector<CentroidSample> fp_gp, fp_final;
  unsigned fp_checkpoints = 0, fp_sta_calls = 0, fp_resized = 0, fp_repairs = 0;
  // Global placement and the edits leave some cells on a macro, where none of them can stay. The steps that follow size the design and
  // plan its clock tree for the positions returned here, so these cells go beside the macro now and not only before the first route.
  // The clock tree and the buffers of later steps stay on a soft blockage, and in the margin of a macro unless the legalizer keeps every
  // cell out of it. Every cell stays there once a global route has needed the margins.
  bool margins_open = options.legroute_options.open_margins;
  const auto off_macros = [&](dp::Design& design) {
    Late_cells late;
    late.halos = margins_open || options.legroute_options.margin_repeaters;
    late.cell.assign(size_t(design.num_movable), margins_open);
    for (size_t i = 0; i < std::min(late.cell.size(), v.cells.size()); ++i) {
      late.cell[i] = margins_open || gcell::placed_late(v.cells[i].name);
    }
    const auto& core = design.layout;
    for (const auto& e : ph::placement_exclusions(blockage_frame(v), {core.xl, core.yl, core.xh, core.yh})) {
      if (e.kind == ph::Placement_mask::hard) {
        late.closed.push_back({e.rect.xl, e.rect.yl, e.rect.xh, e.rect.yh});
      }
    }
    for (const auto& c : v.cells) {
      if (ph::placement_mask({c.name, c.macro, c.place}, tech) == ph::Placement_mask::hard) {
        const auto& at = c.place;
        late.closed.push_back({double(at.x), double(at.y), double(at.x + at.width), double(at.y + at.height)});
      }
    }
    return clear_macros(design, control.target_density, late);
  };
  const auto leave_macros = [&] { return provisional_cells && (!defer_macro_cells || options.quick) && off_macros(v.design) > 0; };

  const double initial_hpwl = [&] {
    auto d = v.design;
    std::fill(d.net_weights.begin(), d.net_weights.end(), 1);
    return dp::hpwl(d);
  }();
  Eco_stats eco;
  if (options.timing_seed || options.retain_placement || options.analyze_colors_only) {
    metrics.legal = false;
  } else if (macro_solved && !cache.reused) {
    metrics = macro_run->result.placement;
    metrics.legal = native_legal(v, tech, v.design);
    metrics.hpwl = dp::hpwl(v.design);
  } else if (!cache.hit && previous && options.full && !adjustable_io && !macro_pin_adjust && macro_tracks_valid(v, tech, v.design)) {
    // The ECO path keeps imported IO positions; slot only the new terminals,
    // treating the imported ones as fixed obstacles for assign_io.
    if (std::any_of(v.fp.terminals.begin(), v.fp.terminals.end(), [&](const auto& t) { return t.status != Status::FIXED && !imported_pos.contains(t.name); })) {
      std::vector<Status> saved;
      for (auto& t : v.fp.terminals) {
        saved.push_back(t.status);
        if (imported_pos.contains(t.name)) {
          t.status = Status::FIXED;
        }
      }
      assign_io(v, tech, options);
      for (size_t i = 0; i < saved.size(); ++i) {
        v.fp.terminals[i].status = saved[i];
      }
      make_arrays(v, tech);
    }
    auto changed = options.changed_cells;
    if (changed.empty() && cached_reference && cache.changed) {
      for (const auto& c : v.cells) {
        if (!c.locked && c.place.status != Status::FIXED && c.place.status != Status::LOCKED) {
          changed.push_back(c.name);
        }
      }
    }
    if (options.freeze_eco_exterior) {
      if (multirow_cells || (options.wished && !options.route_handoff)) {
        throw std::runtime_error("scoped ECO requires legal single-row placement");
      }
      metrics = local_place(v, tech, options, *previous, changed, eco);
    } else if (defer_multirow_edits || options.route_handoff || (options.wished && options.legalize_cells)) {
      // Wished positions: the base is not legal, so the edit keeps its seed and the cells it did not touch stay where
      // they are. Nothing legalizes here; the router does.
      spread_wished_edits(v, tech, *previous, changed, options.density);
      // A tie cell an edit added has no position of its own yet (seeded at the origin): it goes to its load.
      localize_tie_sites(v, tech, options.technology().cells, options.preserve_imported_ties, true);
      make_arrays(v, tech);
      if (leave_macros()) {
        capture(v, tech, false);
      }
      metrics.legal = false;
    } else if (options.legalize_cells && legalize_edits(v, tech, *previous, changed, eco, options.eco_trace_cells, options.eco_connectivity_weight)) {
      metrics.legal = true;
    } else {
      metrics = local_place(v, tech, options, *previous, changed, eco);
      if (eco.released_locks) {
        cache = {0, hashes.size(), false};  // reused blocks were movable, as below
      }
    }
  } else if (options.freeze_eco_exterior) {
    throw std::runtime_error("the ECO requires an accepted placement with fixed IO and valid macro tracks");
  } else if (!cache.hit) {
    if (chunk_seeded && !options.restart_seed && !settled_io) {
      if (macro_pin_adjust) {
        adjust_pins(v.design, 0, true, true);
      } else {
        assign_io(v, tech, options);
      }
      make_arrays(v, tech);
    } else if (!macro_active && !options.restart_seed && !settled_io) {
      // This prototype determines automatic IO locations. Keep it a plain GP
      // (no post-density continuation) so a cohesion comparison starts with the
      // same fixed IOs and GP seed.
      const auto scratch_cells = v.centroids ? v.cells : std::vector<Cell>{};
      auto prototype = control;
      prototype.magnet.enabled = false;
      prototype.progress_observer = {};
      prototype.cohesion_weight = 0;
      prototype.fixed_macro_overlap_weight = 0;
      prototype.macro_cell_density_weight = 0;
      prototype.macro_density_pull_weight = 0;
      prototype.wirelength_gamma_end = .05;
      prototype.post_density_factor = 0;
      prototype.macro_align_weight = 0;
      prototype.macro_snap = false;
      prototype.scale_macro_density = false;
      prototype.automatic_bins = prototype.exact_macro_density = prototype.adaptive_density = false;
      prototype.routability = prototype.improved_routability = false;
      prototype.macro_overlap_weight = prototype.macro_jitter = 0;
      if (options.io_iterations) {
        prototype.max_iterations = options.io_iterations;
      }
      prototype.schedule_iterations = 0;
      prototype.centroid_weight = 0;
      prototype.centroid_repulsion_weight = 0;
      prototype.centroid_adaptive_repulsion = false;
      metrics = dreamplace(v.design, prototype);
      // The IO prototype can move the banks. Keep its cell estimates but start macro GP at the requested poses.
      capture(v, tech, false, seeded_macros && movable_bank);
      if ((v.centroids && options.fp_pin_adjust) || macro_pin_adjust) {
        adjust_pins(v.design, 0, true, !(v.centroids && options.fp_pin_adjust));
      } else {
        assign_io(v, tech, options);
      }
      if (v.centroids) {
        v.cells = scratch_cells;
      }
      make_arrays(v, tech);
    }
    control.legalize = options.full && !terminal_active;
    // Wished positions: with the router to own the sites, a placement that optimization
    // follows keeps its cells where global placement wished them. Macros are still legalized (the existing macro-only
    // mode, which keeps the before-legalization hooks), cells are not.
    control.macro_only_legalize = control.legalize && provisional_cells;
    control.detailed_place = !options.learning_probe && control.legalize && !provisional_cells && (!movable_macros || options.macro_detailed_place);
    if (options.snapshots || v.centroids) {
      control.observer_interval = options.iterations + 1;
      control.observer = [&](const dp::Design& snapshot, dp::PlacementStage stage, int iteration) {
        if (options.snapshots
            && (stage == dp::PlacementStage::global_placement || stage == dp::PlacementStage::legalization
                || stage == dp::PlacementStage::detailed_placement)) {
          auto frame = v.fp;
          frame.components.clear();
          frame.nets.clear();
          for (size_t i = 0; i < v.cells.size(); ++i) {
            const auto& cell = v.cells[i];
            auto place = cell.place;
            place.x = std::llround(snapshot.node_x[i]);
            place.y = std::llround(snapshot.node_y[i]);
            if (!snapshot.node_orientation.empty()) {
              place.orientation = physical_orientation(snapshot.node_orientation[i]);
            }
            if (i < static_cast<size_t>(snapshot.num_movable)) {
              place.status = Status::PLACED;
              if (!provisional_cells && stage != dp::PlacementStage::global_placement && tech.macros.at(cell.macro).klass.starts_with("CORE")) {
                // capture() applies physical CORE row flips after the native
                // solver. Export the same legal orientation without mutating it.
                auto observed = cell;
                observed.place = place;
                wished_row(v, observed.place, snapshot.layout.row_height);
                const auto row = static_cast<size_t>(std::llround((observed.place.y - v.fp.rows.front().y) / snapshot.layout.row_height));
                if (row >= v.fp.rows.size()) {
                  throw std::runtime_error("placed cell outside rows: " + cell.name + " y " + std::to_string(place.y));
                }
                if (!apply_row_orientation(observed, tech, v.fp.rows[row].orientation)) {
                  throw std::runtime_error("cell cannot use flipped row: " + cell.name);
                }
                place.orientation = observed.place.orientation;
              }
            }
            frame.components.push_back({cell.name, cell.macro, place});
          }
          for (size_t i = 0; i < frame.terminals.size(); ++i) {
            frame.terminals[i].x = std::llround(snapshot.node_x[v.terminal_begin + i]);
            frame.terminals[i].y = std::llround(snapshot.node_y[v.terminal_begin + i]);
          }
          snapshot_nets(frame, v);
          const std::string name = stage == dp::PlacementStage::global_placement ? "before_legalization.def"
                                   : stage == dp::PlacementStage::legalization   ? "after_legalization.def"
                                                                                 : "after_detailed.def";
          restore_imported_rows(frame, v);
          if (!handoff_rows.empty()) {
            frame.rows = handoff_rows;
            frame.components.insert(frame.components.end(), handoff_cells.begin(), handoff_cells.end());
          }
          ph::write_def(frame, options.output_dir + "/" + name);
        }
        if (stage == dp::PlacementStage::centroid_start) {
          centroid_initial = summarize_centroids(snapshot);
        } else if (stage == dp::PlacementStage::global_placement) {
          centroid_gp = summarize_centroids(snapshot);
        } else {
          return;
        }
        if (!options.snapshots) {
          return;
        }
        std::vector<mp::NodeInfo> info;
        for (const auto& c : v.cells) {
          info.push_back({c.name});
        }
        info.resize(v.terminal_begin);  // placement-only masks have no signal identity
        for (const auto& t : v.fp.terminals) {
          info.push_back({"@io:" + t.name, {}, {}, false, false, true});
        }
        write_gp_snapshot(snapshot, info, options.output_dir + (stage == dp::PlacementStage::centroid_start ? "/gp_start.json" : "/gp.json"), iteration);
      };
    }
    if (options.fp_place && (!v.design.centroid_groups.empty() || adjustable_io)) {
      control.centroid_distance_attraction = options.fp_distance_attraction;
      control.centroid_attraction_outside = options.fp_attraction_outside;
      auto fp_control = control;
      fp_control.magnet.enabled = false;
      // Macro-cell pressure belongs to macro GP, after this FP solve.
      fp_control.macro_cell_density_weight = 0;
      fp_control.macro_density_pull_weight = 0;
      fp_control.route = route_policy(options, options.fp_route);
      fp_control.routability = fp_control.improved_routability = options.routability && fp_control.route.model != dp::RouteModel::off;
      // This experiment acts during macro GP, after the optional FP stage.
      if (options.macro_align_global) {
        fp_control.macro_align_weight = 0;
      }
      fp_control.legalize = fp_control.detailed_place = fp_control.macro_only_legalize = false;
      fp_control.macro_only_legalize = false;
      fp_control.centroid_weight = options.fp_attraction;
      fp_control.centroid_align_weight = options.fp_align_weight;
      fp_control.centroid_align_sigma = options.fp_align_sigma;
      fp_control.centroid_align_start = options.fp_align_start;
      fp_control.centroid_align_full = options.fp_align_full;
      fp_control.centroid_parent_weight = options.fp_parent_weight;
      fp_control.centroid_parent_outside = options.fp_parent_outside;
      fp_control.centroid_repulsion_weight = options.fp_repulsion;
      fp_control.centroid_adaptive_repulsion = true;
      fp_control.max_iterations = options.fp_iterations ? options.fp_iterations : options.iterations;
      fp_control.observer_interval = fp_control.max_iterations + 1;
      // The FP stage has its own history and physical before-snap snapshot.
      fs::create_directories(options.output_dir);
      std::ofstream fp_progress(options.output_dir + "/fp_history.jsonl");
      if (!fp_progress) {
        throw std::runtime_error("cannot write floorplan progress history");
      }
      fp_control.progress_observer = [&](const dp::GpSample& sample) {
        fp_progress << std::format(
            R"({{"iteration":{},"overflow":{},"hpwl_dbu":{},"centroid_max_overlap":{},"centroid_align_pairs":{},"centroid_align_residual":{},"centroid_align_ramp":{},"centroid_align_force":{},"centroid_parent_edges":{},"centroid_parent_max_distance":{},"centroid_parent_force":{}}})",
            sample.iteration, sample.overflow, sample.hpwl, sample.centroid_max_overlap, sample.centroid_align_pairs, sample.centroid_align_residual,
            sample.centroid_align_ramp, sample.centroid_align_force, sample.centroid_parent_edges, sample.centroid_parent_max_distance,
            sample.centroid_parent_force)
                    << '\n';
        fp_progress.flush();
      };
      const auto observer = control.observer;
      fp_control.observer = [&](const dp::Design& snapshot, dp::PlacementStage stage, int iteration) {
        if (stage != dp::PlacementStage::centroid_start && stage != dp::PlacementStage::global_placement) {
          return;
        }
        if (!options.snapshots) {
          return;
        }
        std::vector<mp::NodeInfo> info;
        for (const auto& c : v.cells) {
          info.push_back({c.name});
        }
        info.resize(v.terminal_begin);
        for (const auto& t : v.fp.terminals) {
          info.push_back({"@io:" + t.name, {}, {}, false, false, true});
        }
        write_gp_snapshot(snapshot, info, options.output_dir + (stage == dp::PlacementStage::centroid_start ? "/fp_start.json" : "/fp_gp.json"), iteration);
      };
      if (options.fp_pin_adjust && !settled_io) {
        fp_control.terminal_interval = options.fp_pin_interval;
        fp_control.terminal_update = pin_updater(false);
      }
      std::map<std::string, Point> timed_positions;
      bool fp_checkpoint_forced = false;
      if (options.fp_evaluate && options.fp_timing_interval > 0) {
        v.frozen_centroids = v.design.centroid_groups;
        v.frozen_hierarchy_centroids = v.hierarchy_centroids;
        v.frozen_color_names = v.design.centroid_color_names;
        if (v.placement_colors) {
          for (size_t i = 0; i < v.cells.size(); ++i) {
            v.frozen_placement_owner[v.cells[i].name] = v.fp_coloring.owner[i];
          }
        }
        for (const auto& group : v.design.centroid_groups) {
          std::vector<std::string> names;
          for (int i : group.nodes) {
            names.push_back(v.cells.at(i).name);
          }
          v.frozen_members.push_back(std::move(names));
        }
        fp_control.checkpoint_interval = options.fp_timing_interval;
        fp_control.checkpoint_final = options.fp_timing_movement > 0;
        fp_control.checkpoint_after_density = options.fp_timing_after_density;
        // Overflow milestones must respect an explicit request to defer timing until the density target.
        if (options.gp_rank && !options.fp_resize && !fp_control.checkpoint_after_density) {
          fp_control.checkpoint_overflow_milestones = options.timing_milestones;
        }
        fp_control.checkpoint_observer = [&](const dp::GpCheckpointSample& sample) { fp_checkpoint_forced = sample.forced; };
        fp_control.checkpoint = [&](const dp::Design& physical, int iteration) {
          const double movement = checkpoint_movement(physical, v.cells, timed_positions, options.bins);
          const bool final = iteration == fp_control.max_iterations || fp_checkpoint_forced;
          const char* trigger = options.fp_timing_after_density ? (final ? "final" : "density-ready") : "interval";
          if (options.fp_timing_movement > 0) {
            if (defer_timing_checkpoint(options, fp_checkpoints, final, iteration, fp_control.max_iterations, movement)) {
              return dp::GpUpdate{};
            }
            trigger = final ? "final" : fp_checkpoints ? "movement" : "initial";
          }

          const auto timing_start = std::chrono::steady_clock::now();
          fs::create_directories(options.output_dir);
          // This snapshot may overlap: STA needs physical pins/RC, not a legal DEF.
          v.design = physical;
          for (size_t i = 0; i < v.cells.size(); ++i) {
            v.cells[i].place.x = std::llround(physical.node_x[i]);
            v.cells[i].place.y = std::llround(physical.node_y[i]);
          }
          Result checkpoint;
          checkpoint.prects = v.prects;
          checkpoint.graph = result.graph;
          checkpoint.net_weights = v.weights;
          checkpoint.fp_library = result.fp_library;
          checkpoint.fp_buffer_origins = result.fp_buffer_origins;
          snapshot_frame(checkpoint.floorplan, v);
          const auto baseline = v;
          const auto baseline_owner = result.fp_library;
          const auto refresh = [&](Result& state) {
            refresh_floorplan_view(v, baseline, state, tech, options.unknown_const_zero,
                                   options.ignore_tie || options.cell_constants == Cell_constants::logical);
            state.pin_locations.clear();
            state.parasitics = estimate_partial_rc(v, tech, options, &state.pin_locations);
            record_poses(*state.parasitics, v);
          };
          refresh(checkpoint);
          const auto evaluate = [&](const Result& state) {
            ++fp_sta_calls;
            auto feedback = options.gp_rank && !options.fp_resize ? options.gp_rank({state.graph, state.parasitics, v.ignored}) : options.fp_evaluate(state);
            return prects_data_timing(std::move(feedback), v.ignored);
          };
          const auto before = evaluate(checkpoint);
          auto after = before;
          unsigned resized = 0, proposed = 0, repairs = 0;
          const auto sta_before_repair = fp_sta_calls;
          const auto policy = options.mutation_policy();
          if (options.fp_resize && (!policy.no_sizing || !policy.no_buffer_edits)) {
            const auto sized = options.resize_engine == "new" ? resize_floorplan_engine(checkpoint, options, before, evaluate, refresh)
                                                              : repair_floorplan(checkpoint, options, before, evaluate, refresh);
            after = sized.timing;
            resized = sized.accepted;
            proposed = sized.proposed;
            repairs = sized.repair_accepted;
            std::ofstream(options.output_dir + "/fp_repair_" + std::to_string(iteration) + ".json") << sized.report;
            // Replace the graph before its owning library: members assign in
            // declaration order, which would otherwise drop the old library first.
            result.graph = checkpoint.graph;
            result.fp_library = checkpoint.fp_library;
            result.fp_buffer_origins = checkpoint.fp_buffer_origins;
          }
          const auto target = timing_weights(*checkpoint.parasitics, after, options.timing_min_weight, options.timing_max_weight, options.timing_margin,
                                             options.timing_exponent);
          if (target.empty()) {
            throw std::runtime_error("FP timing has no constrained data nets for weighting");
          }
          refresh_timing_weights(checkpoint, options, after, weight_roles);
          v.weights = checkpoint.net_weights;
          make_arrays(v, tech);
          timed_positions.clear();
          for (const auto& c : v.cells) {
            timed_positions.emplace(c.name, Point{c.place.x, c.place.y});
          }
          ++fp_checkpoints;
          fp_resized += resized;
          fp_repairs += repairs;
          fs::create_directories(options.output_dir);
          std::ofstream trace(options.output_dir + "/fp_timing.jsonl", fp_checkpoints == 1 ? std::ios::trunc : std::ios::app);
          trace << std::format(
              R"({{"iteration":{},"trigger":"{}","movement_bins":{},"timing_seconds":{},"weighted_nets":{},"sta_calls":{},"resize_proposed":{},"resize_accepted":{},"repair_accepted":{},"before_delay":{},"after_delay":{},"time_unit_ps":{},"ranking_only":{}}})",
              iteration, trigger, movement, std::chrono::duration<double>(std::chrono::steady_clock::now() - timing_start).count(), target.size(),
              1 + fp_sta_calls - sta_before_repair, proposed, resized, repairs, before.ranking_only ? "null" : std::format("{}", before.delay),
              after.ranking_only ? "null" : std::format("{}", after.delay), after.time_unit_ps, after.ranking_only)
                << '\n';
          if (!trace) {
            throw std::runtime_error("cannot write FP timing checkpoint report");
          }
          dp::GpUpdate update;
          update.replacement = v.design;
#ifdef DREAMPLACE_NATIVE_PIN_TIMING_API
          if (after.critical_targets) {
            update.replacement->pin_timing
                = shared_pin_timing(v.pins, v.design, after, options, timing_weight_controls(checkpoint, options, after, weight_roles));
            std::ranges::fill(update.replacement->net_weights, 1.);
          } else if (options.timing_pull > 0) {
            Ranked_pins ranked;  // a repair may have changed the pins
            update.replacement->pin_timing
                = pull_slow_paths(v.pins, v.design, after, options, timing_weight_controls(checkpoint, options, after, weight_roles), ranked);
            if (update.replacement->pin_timing) {
              std::ranges::fill(update.replacement->net_weights, 1.);
            }
          }
#endif
          weight_crossings(v, update.replacement->net_weights);
          if (after.wns) {
            update.timing_violation = std::max(0., -*after.wns);
            if (options.gui) {  // read-only: the numbers this checkpoint already computed
              options.gui->set_timing(*after.wns * after.time_unit_ps, after.tns ? *after.tns * after.time_unit_ps : std::nan(""), iteration);
            }
          }
          for (const auto& c : v.cells) {
            const auto old = baseline.cell.find(c.name);
            update.previous_node.push_back(old == baseline.cell.end() ? -1 : int(old->second));
          }
          append_previous_boundary(update.previous_node, v, baseline);
          return update;
        };
      }
      const bool fp_hint_only = !fp_control.macro_pull_update || fp_control.macro_pull_interval <= 0;
      if (!hint_scopes.empty() && (has_hints || options.gui)) {
        placement_hints.emplace(hint_input(), hint_design, hint_scopes, hint_objects(), tech.dbu);
        placement_hints->seed(v.design);
        placement_hints->attach(fp_control, hint_objects, bool(options.gui));
      }
      gui_attach(fp_control, options, v, tech, result, "fp", gui_intent(fp_control));
      fp_metrics = gui_native_place(v.design, fp_control, options, [&] { return fp_hint_only && placement_hints && !placement_hints->has_pull_hints(); });
      if (options.after_stage) {
        auto view = v;
        capture(view, tech, false);
        Result checkpoint;
        checkpoint.prects = v.prects;
        checkpoint.graph = result.graph;
        checkpoint.fp_library = result.fp_library;
        snapshot_frame(checkpoint.floorplan, view);
        checkpoint.parasitics = estimate_partial_rc(view, tech, options, &checkpoint.pin_locations);
        for (const auto& c : view.cells) {
          c.node.attr(attrs::place).set(c.place);
        }
        record_poses(*checkpoint.parasitics, view);
        if (options.after_stage(Placement_stage::floorplan, checkpoint)) {
          throw Placement_restart(checkpoint.floorplan, Placement_stage::floorplan);
        }
      }
      fp_gp = summarize_centroids(v.design);
      for (size_t i = 0; i < fp_gp.size(); ++i) {
        const auto& g = v.design.centroid_groups[i];
        const auto& p = fp_gp[i];
        fp_before.push_back(
            {g.name, p.x, p.y, std::sqrt((g.repulsion_area < 0 ? p.area : g.repulsion_area) / (std::acos(-1.) * options.density)), p.area, g.family, g.parent});
      }
      const auto& l = v.design.layout;
      if (options.fp_snap_enabled) {
        const flow_trace::Step snap_step("snap");
        // A centroid radius estimates dispersed cell area. A wide hierarchy
        // can occupy the rectangular frame even when its equivalent disk
        // is wider than the short side. Fit its target inside the frame and
        // retain the original demand radius in the floorplan report.
        auto targets = fp_before;
        const double max_radius = 0.5 * std::min(l.xh - l.xl, l.yh - l.yl);
        for (auto& target : targets) {
          target.radius = std::min(target.radius, max_radius);
        }
        fp_snap = snap_centroid_targets(targets, v.hierarchy_centroids, l, options.fp_snap);
      } else {
        // A true bypass: do not call the point fitter or repair its circles.
        fp_snap.emplace();
        fp_snap->circles = fp_before;
        fp_snap->maximum_overlap = fp_metrics.centroid.max_circle_overlap;
      }
      if (control.max_iterations > 0 && options.fp_anchor > 0) {
        for (const auto& p : fp_snap->circles) {
          v.design.centroid_targets.emplace_back(p.x, p.y);
        }
      }
      // Warm-start the next mixed-size GP at the FP positions, with fixed
      // targets and NO centroid repulsion. Cells/macros are still movable.
      control.centroid_anchor_macros_only = options.fp_anchor_macros_only && !v.design.centroid_targets.empty();
      control.centroid_weight = options.fp_anchor;
      control.centroid_repulsion_weight = 0;
      control.centroid_adaptive_repulsion = false;
      control.macro_jitter = 0;
      control.observer = observer;
      if (control.max_iterations == 0) {
        // Direct macro-frame control: legalize the completed floorplan GP,
        // without another GP or frozen centroid targets. Export its input frame.
        centroid_gp = fp_gp;
        if (control.observer) {
          control.observer(v.design, dp::PlacementStage::global_placement, 0);
        }
      }
      if (!fp_snap->feasible) {
        std::print(stderr, "WARNING: floorplan snap retained {} unresolved families; max circle penetration {:.6f}\n", fp_snap->infeasible_families,
                   fp_snap->maximum_overlap);
      }
    }
    if (options.fp_place) {
      flow_trace::stage(stage_category);  // the floorplan GP and its snap are done
    }
    if (seed_macro && options.fp_place) {
      auto targets = v.design.centroid_targets;
      capture(v, tech, false);
      const bool seeded = install_macro_seed(v, tech, options, hint_design, movable_bank);
      v.design.centroid_targets = std::move(targets);
      if (seeded && !movable_bank) {
        movable_macros = false;
      }
      if (seeded && !options.restart_seed) {
        std::vector<Status> statuses;
        for (auto& t : v.fp.terminals) {
          statuses.push_back(t.status);
          if (imported_pos.contains(t.name) || t.status == Status::LOCKED) {
            t.status = Status::FIXED;
          }
        }
        assign_io(v, tech, options);
        for (size_t i = 0; i < statuses.size(); ++i) {
          v.fp.terminals[i].status = statuses[i];
          v.design.node_x[v.terminal_begin + i] = v.fp.terminals[i].x;
          v.design.node_y[v.terminal_begin + i] = v.fp.terminals[i].y;
        }
      }
    }
    // The second mixed-size solve must refresh its own RC/criticalities. FP
    // weights alone become stale as macros settle around the frozen centroids.
    // This callback changes only the objective: macro geometry, centroid targets
    // and graph topology stay unchanged. Electrical repair follows legal GP.
    std::vector<Point> macro_timed_positions;  // by v.cells index (empty: no timed placement yet)
    std::shared_ptr<Tree_cache> tree_cache;    // the wire trees' identity, for the life of this placement
    // Set while the legroute gate's planning GP asks for a refresh: its weights steer that GP only, so the per-refresh
    // weight report (<stage>_weights.json, a full second weighting and every net in JSON) keeps the last GP refresh.
    bool planning_refresh = false;
    // A planning slice holds the netlist and its control roles fixed. Its ranked clock flags can
    // change with each timing evaluation, so retain the exact indices and their immutable layout.
    std::shared_ptr<const Timing_feedback::Ranking::Layout> planning_clock_layout;
    Ranked_pins ranked_pins;  // of the pulls between the pins of slow paths
    bool weigh_nets = false;  // whole nets have the weights: the reader of the update knows no pulls between pins
    std::vector<size_t> planning_clock_pins;
    Prects_networks planning_controls;
    unsigned macro_checkpoints = 0;
    bool macro_checkpoint_forced = false;
    double macro_checkpoint_overflow = 0;
    if (macro_pin_adjust) {
      control.terminal_interval = options.macro_pin_interval;
      control.terminal_update = pin_updater(true);
    }
    const bool final_timing = !defer_macro_cells && !movable_macros && !options.fp_place;
    if (options.native_gp_timing && !final_timing) {
      throw std::invalid_argument("native GP pin timing requires fixed-macro final cell placement");
    }
    Timing_feedback final_gp_timing, trial_gp_timing;
    bool final_gp_timing_started = false;
    int last_final_timing_iteration = -1;
    bool trial_scoring = false;
    const char* timing_stage = final_timing ? "final" : "macro";
    bool legal_timing_snapshot = false;
    bool save_macro_gp_timing = false;
    if ((movable_macros || final_timing || defer_macro_cells) && options.fp_evaluate
        && (options.macro_timing_interval > 0 || (defer_macro_cells && options.after_stage))) {
      control.checkpoint_interval = options.macro_timing_interval;
      control.checkpoint_final = true;
      control.checkpoint_start = final_timing ? options.final_timing_start : 0;
      if (final_timing && control.checkpoint_interval > 0) {
        // Do not converge into final timing before completing the warm-up,
        // except when the user explicitly requested a shorter diagnostic run.
        control.min_iterations = std::max(control.min_iterations, std::min(control.max_iterations, options.final_timing_start));
      }
      control.checkpoint_after_density = options.fp_timing_after_density || (final_timing && options.final_independent_timing);
      // Ranking is needed as the placement spreads into feasible density,
      // including mixed-size macro GP. The interval samples overflow; it must
      // not run a full ranking update at every sample on large macro designs.
      if ((final_timing || options.gp_rank) && !options.native_gp_timing && !options.fp_timing_after_density) {
        control.checkpoint_after_density = false;
        control.checkpoint_overflow_milestones = options.timing_milestones;
      }
      control.checkpoint_observer = [&](const dp::GpCheckpointSample& sample) {
        macro_checkpoint_forced = sample.forced;
        macro_checkpoint_overflow = sample.overflow;
      };
      control.checkpoint = [&](const dp::Design& physical, int iteration) {
        const auto started = std::chrono::steady_clock::now();
        const bool final = macro_checkpoint_forced || iteration == control.max_iterations;
        if (final_timing && options.final_timing_schedule == "late" && !trial_scoring && !final && last_final_timing_iteration >= 0) {
          // Start with sparse timing after warm-up, then increase cadence in
          // the last half/quarter. Forced/final scoring is always fresh.
          const double timing_progress = double(iteration - options.final_timing_start) / std::max(1, control.max_iterations - options.final_timing_start);
          const int multiple = timing_progress < .5 ? 4 : timing_progress < .75 ? 2 : 1;
          if (int64_t(iteration) - last_final_timing_iteration < int64_t(control.checkpoint_interval) * multiple) {
            return dp::GpUpdate{};
          }
        }
        const double movement = checkpoint_movement(physical, v.cells, macro_timed_positions, options.bins);
        if (!trial_scoring && defer_timing_checkpoint(options, macro_checkpoints, final, iteration, control.max_iterations, movement)) {
          return dp::GpUpdate{};
        }
        // Names and movable/fixed membership do not change, so native cell
        // and pin indices remain valid for both GP and legal geometry.
        const auto geometry = legal_timing_snapshot ? Geometry_view{v, physical, tech} : Geometry_view{v, physical};
        for (size_t i = 0; i < geometry.view.cells.size(); ++i) {
          // STA validates graph poses against the RC provenance. Do not update
          // v.cells: the original placement remains the base for later trials.
          geometry.view.cells[i].node.attr(attrs::place).set(geometry.pose(i));
        }
        Result checkpoint;
        checkpoint.prects = v.prects;
        checkpoint.graph = result.graph;
        checkpoint.fp_library = result.fp_library;
        const bool ranking = options.gp_rank && !trial_scoring;
        if (!ranking) {
          checkpoint.net_weights = v.weights;
          snapshot_frame(checkpoint.floorplan, geometry);
        }
        fs::create_directories(options.output_dir);
        // Ordinary ranking consumes RC, not a duplicate string-keyed map of
        // every pin position. The selected macro handoff still owns that map.
        auto* pin_locations = !ranking || save_macro_gp_timing ? &checkpoint.pin_locations : nullptr;
        // Ranking from numeric trees: no RC strings, no hash text, no pin-location map; only a skeleton of the nets.
        const bool from_trees = ranking && options.gp_rank_trees && !save_macro_gp_timing;
        std::optional<timing::fast::Wire_trees> wire_trees;
        if (trial_scoring) {
          // Trial coordinates must not change the topology retained by the accepted placement.
          checkpoint.parasitics = estimate_partial_rc(geometry, tech, options, pin_locations);
        } else {
          if (!tree_cache) {
            tree_cache = make_tree_cache(geometry);
          }
          checkpoint.parasitics = from_trees ? tree_cache->skeleton : std::make_shared<ph::Parasitics>();
          wire_trees
              = estimate_wire_trees(geometry, tech, options, *tree_cache, from_trees ? nullptr : checkpoint.parasitics.get(), pin_locations, final_gp_timing);
        }
        if (!from_trees) {
          record_poses(*checkpoint.parasitics, geometry);
        }
        // Propagation belongs to untimed GP. Do not defer STA to finish jumps.
        final_gp_timing_started |= final_timing;
        auto timing = prects_data_timing(from_trees ? options.gp_rank_trees({checkpoint.graph, *wire_trees, checkpoint.parasitics, v.ignored})
                                         : ranking  ? options.gp_rank({checkpoint.graph, checkpoint.parasitics, v.ignored})
                                                    : options.fp_evaluate(checkpoint),
                                         v.ignored);
        if (trial_scoring) {
          trial_gp_timing = timing;
          return dp::GpUpdate{};  // Losing branches never refresh shared weights or timing history.
        }
        dp::GpUpdate topology_update;
        topology_update.stop_movable_updates = final_gp_timing_started;
        // Electrical/topology repair runs after GP on legal geometry. Trial
        // buffering of provisional GP coordinates must not trigger full STA.
        final_gp_timing = timing;
        last_final_timing_iteration = iteration;
        Prects_networks controls;
        const auto* active_controls = &controls;
        if (planning_refresh && ranking && timing.ranking() && timing.ranking()->layout
            && timing.ranking()->values.size() == timing.ranking()->layout->labels.size()) {
          std::vector<size_t> clock_pins;
          for (size_t i = 0; i < timing.ranking()->values.size(); ++i) {
            if (timing.ranking()->values[i].clock) {
              clock_pins.push_back(i);
            }
          }
          if (planning_clock_layout != timing.ranking()->layout || planning_clock_pins != clock_pins) {
            snapshot_frame(checkpoint.floorplan, geometry);
            planning_controls = timing_weight_controls(checkpoint, options, timing, weight_roles);
            planning_clock_layout = timing.ranking()->layout;
            planning_clock_pins = std::move(clock_pins);
          }
          active_controls = &planning_controls;
        } else {
          if (ranking) {
            snapshot_frame(checkpoint.floorplan, geometry);
          }
          controls = timing_weight_controls(checkpoint, options, timing, weight_roles);
        }
        smooth_timing_weights(v.weights, *checkpoint.parasitics, options, timing, active_controls);
        dp::GpUpdate update = std::move(topology_update);
        {
          // The drivers in label order, matched to the sorted weights in one walk: no label text is built.
          std::vector<std::pair<Pin_label, uint32_t>> labels;
          labels.reserve(v.drivers.size());
          for (const auto& driver : v.drivers) {
            labels.emplace_back(Pin_label(driver.instance, driver.pin), static_cast<uint32_t>(labels.size()));
          }
          std::ranges::sort(labels, [](const auto& a, const auto& b) { return a.first < b.first; });
          const auto base = update.net_weights.size();
          update.net_weights.resize(base + v.drivers.size(), 1.);
          auto found = v.weights.begin();
          for (const auto& [label, index] : labels) {
            while (found != v.weights.end() && label > found->first) {
              ++found;
            }
            if (found != v.weights.end() && label == found->first) {
              update.net_weights[base + index] = found->second;
            }
          }
        }
#ifdef DREAMPLACE_NATIVE_PIN_TIMING_API
        if (timing.critical_targets) {
          update.pin_timing = shared_pin_timing(v.pins, physical, timing, options, *active_controls);
          std::ranges::fill(update.net_weights, 1.);
        } else if (options.timing_pull > 0 && !weigh_nets) {
          if (auto pulls = pull_slow_paths(v.pins, physical, timing, options, *active_controls, ranked_pins)) {
            update.pin_timing = std::move(pulls);
            std::ranges::fill(update.net_weights, 1.);
          } else if (physical.pin_timing && physical.pin_timing->enabled()) {
            // An absent update preserves the previous pulls. Clear them when
            // the new checkpoint can supply only whole-net weights.
            update.pin_timing.emplace();
          }
        }
#endif
        weight_crossings(v, update.net_weights);
        if (timing.wns) {
          update.timing_violation = std::max(0., -*timing.wns);
          if (options.gui) {
            options.gui->set_timing(*timing.wns * timing.time_unit_ps, timing.tns ? *timing.tns * timing.time_unit_ps : std::nan(""), iteration);
          }
        }
        macro_timed_positions.clear();
        macro_timed_positions.reserve(v.cells.size());
        for (size_t i = 0; i < v.cells.size(); ++i) {
          const auto pose = geometry.pose(i);
          macro_timed_positions.emplace_back(pose.x, pose.y);
        }
        ++macro_checkpoints;
        std::ofstream trace(options.output_dir + "/" + timing_stage + "_timing.jsonl", macro_checkpoints == 1 ? std::ios::trunc : std::ios::app);
        trace << std::format(
            R"({{"stage":"{}","iteration":{},"forced":{},"overflow":{},"movement_bins":{},"timing_seconds":{},"weighted_nets":{},"max_applied_weight":{},"delay":{},"time_unit_ps":{},"ranking_only":{}}})",
            timing_stage, iteration, final, macro_checkpoint_overflow, movement,
            std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count(),
            std::count_if(v.weights.begin(), v.weights.end(), [](const auto& entry) { return entry.second != 1; }),
            update.net_weights.empty() ? 1. : *std::max_element(update.net_weights.begin(), update.net_weights.end()),
            timing.ranking_only ? "null" : std::format("{}", timing.delay), timing.time_unit_ps, timing.ranking_only)
              << '\n';
        if (!trace) {
          throw std::runtime_error("cannot write macro timing checkpoint report");
        }
        const auto membership = planning_refresh ? std::map<std::string, double>{}
                                                 : timing_weights(*checkpoint.parasitics, timing, options.timing_min_weight, options.timing_max_weight,
                                                                  options.timing_margin, options.timing_exponent);
        if (save_macro_gp_timing) {
          result.macro_gp_timing = Macro_gp_timing{timing, std::move(checkpoint.parasitics), std::move(checkpoint.pin_locations)};
        }
        if (planning_refresh) {
          if (update.replacement) {
            update.replacement->net_weights = std::move(update.net_weights);
            v.design.net_weights = update.replacement->net_weights;
          }
          return update;
        }
        rapidjson::StringBuffer weights_json;
        rapidjson::Writer<rapidjson::StringBuffer> weights_writer(weights_json);
        weights_writer.StartObject();
        weights_writer.Key("stage");
        weights_writer.String(timing_stage);
        weights_writer.Key("checkpoint");
        weights_writer.Uint(macro_checkpoints);
        weights_writer.Key("iteration");
        weights_writer.Int(iteration);
        weights_writer.Key("nets");
        weights_writer.StartArray();
        for (const auto& [driver, weight] : v.weights) {
          weights_writer.StartObject();
          weights_writer.Key("driver");
          weights_writer.String(driver.c_str());
          weights_writer.Key("critical");
          weights_writer.Bool(membership.contains(driver));
          weights_writer.Key("weight");
          weights_writer.Double(weight);
          weights_writer.EndObject();
        }
        weights_writer.EndArray();
        weights_writer.EndObject();
        std::ofstream weights_file(options.output_dir + "/" + timing_stage + "_weights.json");
        weights_file << weights_json.GetString() << '\n';
        if (!weights_file) {
          throw std::runtime_error("cannot write placement weight report");
        }
        if (update.replacement) {
          update.replacement->net_weights = std::move(update.net_weights);
          v.design.net_weights = update.replacement->net_weights;
        }
        return update;
      };
    }
    // The weights that follow from the timing of exactly these coordinates.
    const auto refresh_weights = [&](dp::Design& physical) {
      macro_checkpoint_forced = true;
      const auto update = control.checkpoint(physical, control.max_iterations);
      physical.net_weights = update.net_weights;
      if (update.pin_timing) {
        physical.pin_timing = update.pin_timing;
      }
    };
    // The same before legalization. Detailed placement, which follows it unless the cells stay where they are, knows no pulls between pins.
    const auto time_for_legalizer = [&](dp::Design& physical) {
      weigh_nets = !provisional_cells;
      refresh_weights(physical);
      weigh_nets = false;
    };
    const auto time_trial = [&](const dp::Design& physical) {
      // The timer owns mutable incremental caches. Score serially, restore
      // host graph placements, and leave net weights/normal checkpoints alone.
      std::vector<Ann_place> saved;
      saved.reserve(v.cells.size());
      for (const auto& c : v.cells) {
        saved.push_back(c.node.attr(attrs::place).get());
      }
      const auto restore = [&] {
        trial_scoring = false;
        for (size_t i = 0; i < v.cells.size(); ++i) {
          v.cells[i].node.attr(attrs::place).set(saved[i]);
        }
      };
      trial_scoring = true;
      try {
        control.checkpoint(physical, -1);
      } catch (...) {
        restore();
        throw;
      }
      restore();
    };
    if (final_timing && options.gp_search.enabled) {
      if (!control.checkpoint || options.boundarypins.enabled || options.cell_jump.depth > 1) {
        throw std::invalid_argument("gp_ab requires timing feedback and fixed terminals, with cell_jump at most one");
      }
      control.gp_search = options.gp_search;
      control.trial_timing = [&](const dp::Design& physical) {
        time_trial(physical);
        if (!trial_gp_timing.wns || !trial_gp_timing.tns || !std::isfinite(*trial_gp_timing.wns) || !std::isfinite(*trial_gp_timing.tns)
            || !(trial_gp_timing.time_unit_ps > 0)) {
          throw std::runtime_error("gp_ab requires finite WNS/TNS and a timing unit for every trial");
        }
        const double ns = trial_gp_timing.time_unit_ps / 1000.;
        return std::pair{*trial_gp_timing.wns * ns, *trial_gp_timing.tns * ns};
      };
      control.trial_observer = [&](const dp::GpTrialSample& sample) {
        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
        json.StartObject();
        json.Key("iteration");
        json.Int(sample.iteration);
        json.Key("steps");
        json.Int(sample.steps);
        json.Key("round");
        json.Int(sample.round);
        json.Key("parameter");
        json.String(sample.adjusting_fillers ? "filler_charge" : "local_density_weight");
        json.Key("selected");
        json.Int(sample.selected);
        json.Key("reason");
        json.String(sample.reason.c_str());
        json.Key("priority");
        json.String("rsmt_rudy,wns,hpwl,tns");
        json.Key("relative_tie_bands");
        json.StartArray();
        for (double t :
             {options.gp_search.route_tolerance, options.gp_search.timing_tolerance, options.gp_search.hpwl_tolerance, options.gp_search.timing_tolerance}) {
          json.Double(t);
        }
        json.EndArray();
        const auto score = [&](const dp::GpTrialScore& q) {
          json.StartObject();
          json.Key("rsmt_rudy_overflow");
          json.Double(q.route_overflow);
          json.Key("wns_ns");
          json.Double(q.wns);
          json.Key("hpwl_um");
          json.Double(q.hpwl / tech.dbu);
          json.Key("tns_ns");
          json.Double(q.tns);
          json.Key("physical_overflow");
          json.Double(q.physical_overflow);
          json.Key("route_unroutable_nets");
          json.Int(q.route_unroutable_nets);
          json.Key("route_blocked_pins");
          json.Int(q.route_blocked_pins);
          json.Key("route_measured_nets");
          json.Int(q.route_measured_nets);
          json.Key("route_congestion_overflow");
          json.Double(q.route_congestion_overflow);
          json.Key("route_peak_utilization");
          json.Double(q.route_peak_utilization);
          json.Key("route_detour_wirelength_um");
          json.Double(q.route_detour_wirelength / tech.dbu);
          json.EndObject();
        };
        json.Key("parent");
        score(sample.before);
        json.Key("candidates");
        json.StartArray();
        for (size_t i = 0; i < sample.settings.size(); ++i) {
          json.StartObject();
          json.Key("filler_charge");
          json.Double(sample.settings[i].filler_charge);
          json.Key("local_density_weight");
          json.Double(sample.settings[i].local_weight);
          json.Key("selected");
          json.Bool(i == size_t(sample.selected));
          json.Key("score");
          score(sample.scores[i]);
          json.EndObject();
        }
        json.EndArray();
        json.EndObject();
        std::ofstream trace(options.output_dir + "/gp_ab.jsonl", sample.round ? std::ios::app : std::ios::trunc);
        trace << buffer.GetString() << '\n';
        if (!trace) {
          throw std::runtime_error("cannot write GP A/B trial trace");
        }
      };
    }
    const bool measure_macro_gp = defer_macro_cells && options.after_stage && control.checkpoint;
    if (measure_macro_gp) {
      control.before_legalize = [&](dp::Design& physical) {
        // GP can restore an earlier selected iterate. Measure that exact frame
        // before macro snap, and retain it for the resynthesis callback only.
        save_macro_gp_timing = true;
        time_for_legalizer(physical);
        save_macro_gp_timing = false;
      };
    }
    if (final_timing && ((options.fp_evaluate && control.checkpoint) || options.legalize_timing_strength > 0)) {
      if (!options.fp_evaluate || !control.checkpoint) {
        throw std::invalid_argument("timing-aware legalization requires timing feedback and a positive timing interval");
      }
      control.before_legalize = [&](dp::Design& physical) {
        // The selected GP checkpoint can precede the last iteration. Reanalyze
        // precisely the coordinates handed to the legalizer, never stale weights.
        time_for_legalizer(physical);
        // Fresh priorities also reach the zero-strength control, so comparing
        // displacement costs does not accidentally compare stale detail weights.
        if (options.legalize_timing_strength == 0) {
          return;
        }
        physical.node_legalize_weights.assign(physical.node_x.size(), 1);
        physical.node_legalize_anchor_x = physical.node_x;
        physical.node_legalize_anchor_y = physical.node_y;
        // Rank current cell path slack, including positive-slack designs.
        // Negative-slack normalization alone loses all priorities as soon as
        // every path meets timing, and depends on arbitrary timing units.
        std::vector<std::optional<double>> cell_slacks(v.cells.size());
        std::vector<double> ranked;
        for (size_t i = 0; i < v.cells.size(); ++i) {
          cell_slacks[i] = final_gp_timing.cell_slack(v.cells[i].name);
          if (cell_slacks[i]) {
            ranked.push_back(*cell_slacks[i]);
          }
        }
        std::sort(ranked.begin(), ranked.end());
        ranked.erase(std::unique(ranked.begin(), ranked.end()), ranked.end());
        std::ofstream priorities(options.output_dir + "/legalize_priorities.tsv");
        priorities << "cell\tslack\tcriticality\tweight\tgp_x_dbu\tgp_y_dbu\n";
        for (size_t i = 0; i < v.cells.size(); ++i) {
          double criticality = 0;
          if (cell_slacks[i]) {
            criticality
                = ranked.size() <= 1 ? 1 : 1. - double(std::lower_bound(ranked.begin(), ranked.end(), *cell_slacks[i]) - ranked.begin()) / (ranked.size() - 1);
          }
          if (final_gp_timing.critical_targets) {
            const auto* target = final_gp_timing.critical_targets->find(v.cells[i].name);
            criticality = target ? target->score : 0;
          }
          if (final_gp_timing.critical_targets || criticality >= options.legalize_timing_threshold) {
            physical.node_legalize_weights[i] = 1 + options.legalize_timing_strength * criticality;
          }
          priorities << v.cells[i].name << '\t' << (cell_slacks[i] ? std::format("{}", *cell_slacks[i]) : "nan") << '\t' << criticality << '\t'
                     << physical.node_legalize_weights[i] << '\t' << physical.node_x[i] << '\t' << physical.node_y[i] << '\n';
        }
        if (!priorities) {
          throw std::runtime_error("cannot write timing legalization priorities");
        }
      };
    }
    std::optional<dp::Design> sat_gp;
    std::shared_ptr<const Satlegalize_route_grid> sat_routing;
    std::optional<dp::RudyOptions> sat_route_options;
    if (final_timing && options.satlegalize_options.route_grid) {
      if (!options.fp_evaluate || !control.checkpoint || control.route.model != dp::RouteModel::rsmt || !control.improved_routability || control.automatic_bins
          || options.satlegalize_options.region_width_um || options.satlegalize_options.region_height_um) {
        throw std::invalid_argument(
            "satlegalize bin.grid=route requires timing feedback, explicit rsmt, routability, a non-macro density grid and no "
            "bin.size_um");
      }
      dp::RudyOptions routing;
      routing.bins_x = route_grid_bins(control.auxiliary_bins, control.bins_x);
      routing.bins_y = route_grid_bins(control.auxiliary_bins, control.bins_y);
      routing.horizontal_capacity = control.route_capacity_h;
      routing.vertical_capacity = control.route_capacity_v;
      routing.macro_blockages = routing.pin_access = true;
      routing.model = dp::RudyModel::rsmt;
      routing.degree = control.route.degree;
      routing.accuracy = control.route.accuracy;
      routing.initialize = control.route_initialize;
      sat_route_options = routing;
      const auto prior = control.before_legalize;
      control.before_legalize = [&, prior, routing](dp::Design& physical) {
        if (prior) {
          prior(physical);
        } else {
          time_for_legalizer(physical);
        }
        const auto map = dp::rudy(physical, routing);
        auto grid = std::make_shared<Satlegalize_route_grid>();
        grid->bounds = {physical.layout.xl, physical.layout.yl, physical.layout.xh, physical.layout.yh};
        grid->bins_x = routing.bins_x;
        grid->bins_y = routing.bins_y;
        grid->horizontal = map.horizontal;
        grid->vertical = map.vertical;
        grid->pin_utilization = map.pin_utilization;
        sat_routing = std::move(grid);
        uint64_t geometry = hash_util::kFnv1a64_offset;
        for (const auto& c : v.cells) {
          geometry = hash_text(std::format("{}:{};", c.name, c.macro), geometry);
        }
        for (const auto& [driver, sinks] : v.nets) {
          geometry = hash_text(std::format("{}:{}=", driver.instance, driver.pin), geometry);
          for (const auto& sink : sinks) {
            geometry = hash_text(std::format("{}:{};", sink.instance, sink.pin), geometry);
          }
        }
        const auto bind = [&](const auto& values) {
          geometry = hash_text(std::format("{}:", values.size()), geometry);
          if (!values.empty()) {
            geometry = hash_text(std::string_view(reinterpret_cast<const char*>(values.data()), values.size() * sizeof(values.front())), geometry);
          }
        };
        bind(physical.node_x);
        bind(physical.node_y);
        bind(physical.node_size_x);
        bind(physical.node_size_y);
        bind(physical.node_orientation);
        bind(physical.node_macro);
        bind(physical.pin_offset_x);
        bind(physical.pin_offset_y);
        bind(physical.pin2node);
        bind(physical.flat_net2pin);
        bind(physical.flat_net2pin_start);
        bind(physical.net_mask);
        geometry = hash_text(std::format("{}:{}:{}:{}:{}:{}", physical.layout.xl, physical.layout.yl, physical.layout.xh, physical.layout.yh,
                                         physical.layout.site_width, physical.layout.row_height),
                             geometry);
        const auto weight_hash
            = hash_text(std::string_view(reinterpret_cast<const char*>(physical.net_weights.data()), physical.net_weights.size() * sizeof(double)));
        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
        json.StartObject();
        json.Key("schema");
        json.Int(1);
        json.Key("model");
        json.String("rsmt");
        json.Key("index_order");
        json.String("x*bins_y+y");
        json.Key("bins_x");
        json.Int(routing.bins_x);
        json.Key("bins_y");
        json.Int(routing.bins_y);
        json.Key("bounds_dbu");
        json.StartArray();
        for (double x : {physical.layout.xl, physical.layout.yl, physical.layout.xh, physical.layout.yh}) {
          json.Double(x);
        }
        json.EndArray();
        json.Key("dbu_per_um");
        json.Int64(tech.dbu);
        json.Key("degree");
        json.Int(routing.degree);
        json.Key("accuracy");
        json.Int(routing.accuracy);
        json.Key("capacity_h_per_dbu");
        json.Double(routing.horizontal_capacity);
        json.Key("capacity_v_per_dbu");
        json.Double(routing.vertical_capacity);
        json.Key("macro_blockages");
        json.Bool(routing.macro_blockages);
        json.Key("pin_access");
        json.Bool(routing.pin_access);
        json.Key("geometry_topology_fnv1a64");
        json.String(std::format("{:016x}", geometry).c_str());
        json.Key("net_weights_fnv1a64");
        json.String(std::format("{:016x}", weight_hash).c_str());
        json.Key("net_count");
        json.Uint64(physical.net_weights.size());
        json.Key("overflow");
        json.Double(map.overflow);
        json.Key("max_utilization");
        json.Double(map.max_utilization);
        json.Key("measured_nets");
        json.Int(map.measured_nets);
        json.Key("blocked_pins");
        json.Int(map.blocked_pins);
        json.Key("unroutable_nets");
        json.Int(map.unroutable_nets);
        json.Key("detour_wirelength_dbu");
        json.Double(map.detour_wirelength);
        const auto array = [&](const char* key, const auto& values) {
          json.Key(key);
          json.StartArray();
          for (double value : values) {
            json.Double(value);
          }
          json.EndArray();
        };
        array("horizontal", map.horizontal);
        array("vertical", map.vertical);
        array("pin_utilization", map.pin_utilization);
        array("blocked_fraction", map.blocked_fraction);
        json.EndObject();
        std::ofstream file(options.output_dir + "/sat_route_grid.json");
        file << buffer.GetString() << '\n';
        if (!file) {
          throw std::runtime_error("cannot write SAT route grid");
        }
      };
    }
    auto sat_frame = [&](const dp::Design& physical, bool legal) {
      auto view = v;
      view.design = physical;
      capture(view, tech, legal);
      auto frame = view.fp;
      frame.components.clear();
      for (const auto& c : view.cells) {
        frame.components.push_back({c.name, c.macro, c.place});
      }
      restore_imported_rows(frame, view);
      // DEF PINS and NETS must name the same connection. In particular, a
      // renamed clock net must not leave its top-level terminal on an empty net.
      snapshot_nets(frame, view, options.buffers_after_gr ? &options : nullptr);
      return frame;
    };
    auto sat_install = [&](dp::Design& physical, const ph::Floorplan& frame) {
      for (size_t i = 0; i < v.cells.size(); ++i) {
        physical.node_x[i] = frame.components[i].place.x;
        physical.node_y[i] = frame.components[i].place.y;
        dp::set_orientation_unchecked(physical, i, native_orientation(frame.components[i].place.orientation));
      }
      physical.validate();
    };
    if (final_timing && options.satlegalize && !terminal_active && (!options.optimization_pending || options.region_sat)) {
      if (!options.fp_evaluate || !control.checkpoint) {
        throw std::invalid_argument("satlegalize requires timing feedback and a positive timing interval");
      }
      const auto prior = control.before_legalize;
      control.before_legalize = [&, prior](dp::Design& physical) {
        if (prior) {
          prior(physical);
        } else {
          time_for_legalizer(physical);
        }
        sat_gp = physical;
        auto frame = sat_frame(physical, false);
        if (options.satlegalize_options.region_width_um || options.satlegalize_options.region_height_um || options.satlegalize_options.route_grid) {
          auto sat_options = options.satlegalize_options;
          sat_options.prects = v.prects;
          sat_options.macro_halo_x_dbu = v.halo_x;
          sat_options.macro_halo_y_dbu = v.halo_y;
          sat_options.macro_halos = v.macro_halos;
          sat_options.routing = sat_routing;
          sat_report = satlegalize(tech, frame, final_gp_timing, sat_options);
        } else {
          auto sat_options = options.satlegalize_options;
          sat_options.prects = v.prects;
          sat_report = satlegalize(tech, frame, final_gp_timing, sat_options);
        }
        sat_retained = sat_report->accepted.size();
        sat_install(physical, frame);
      };
    }
    const auto write_legalize_timing = [&](std::string_view stage) {
      std::ofstream report(options.output_dir + "/legalize_timing.jsonl", stage == "global_placement" ? std::ios::trunc : std::ios::app);
      report << std::format(
          R"({{"stage":"{}","wns":{},"tns":{},"violations":{},"electrical_excess":{},"delay":{},"time_unit_ps":{},"ranking_only":{}}})", stage,
          final_gp_timing.wns ? std::format("{}", *final_gp_timing.wns) : "null", final_gp_timing.tns ? std::format("{}", *final_gp_timing.tns) : "null",
          final_gp_timing.ranking_only ? "null" : std::format("{}", final_gp_timing.violations),
          final_gp_timing.ranking_only ? "null" : std::format("{}", final_gp_timing.electrical_excess),
          final_gp_timing.ranking_only ? "null" : std::format("{}", final_gp_timing.delay), final_gp_timing.time_unit_ps, final_gp_timing.ranking_only)
             << '\n';
      if (!report) {
        throw std::runtime_error("cannot write legalization timing report");
      }
    };
    if (final_timing && options.fp_evaluate && control.checkpoint) {
      const auto observer = control.observer;
      control.observer = [&, observer](const dp::Design& physical, dp::PlacementStage stage, int iteration) {
        if (observer) {
          observer(physical, stage, iteration);
        }
        if (stage != dp::PlacementStage::legalization && stage != dp::PlacementStage::detailed_placement) {
          return;
        }
        legal_timing_snapshot = true;
        macro_checkpoint_forced = true;
        control.checkpoint(physical, control.max_iterations);
        legal_timing_snapshot = false;
        write_legalize_timing(stage == dp::PlacementStage::legalization ? "legalization" : "detail");
      };
    }
    // FP has already completed using its cell-derived particles. Final cells
    // receive zero here because their physical macros are fixed.
    control.filler_macro_fraction = movable_macros ? options.macro_filler_fraction : 0;
    control.filler_cell_space = movable_macros && options.macro_fill_cell_space;
    if (final_timing && (options.macro_transparency.enabled() || options.vanished_memory)) {
      control.vanished_memory = options.vanished_memory;
      control.vanished_memory_local_floor = options.vanished_memory_local_floor;
      control.vanished_memory_initial_scale = options.vanished_memory_initial_scale;
      control.vanished_memory_growth_iterations = options.vanished_memory_growth_iterations;
      control.vanished_memory_start = options.vanished_memory_start;
      control.macro_transparency = options.macro_transparency;
      const auto prior_observer = control.observer;
      const int prior_interval = control.observer_interval;
      const int snapshot_start = (options.macro_transparency.always || options.vanished_memory) ? 0 : options.macro_transparency.warmup;
      const auto cycle_end
          = (options.macro_transparency.always || options.vanished_memory)
                ? std::int64_t(control.max_iterations)
                : std::int64_t(options.macro_transparency.warmup) + 2 * std::int64_t(options.macro_transparency.period) * options.macro_transparency.cycles;
      fs::create_directories(options.output_dir + "/macro_transparency");
      std::ofstream nodes(options.output_dir + "/macro_transparency/nodes.tsv");
      nodes << "index\tname\tx_dbu\ty_dbu\twidth_dbu\theight_dbu\tmovable\tmacro\n";
      for (size_t i = 0; i < v.cells.size(); ++i) {
        nodes << std::setprecision(17) << i << '\t' << v.cells[i].name << '\t' << v.design.node_x[i] << '\t' << v.design.node_y[i] << '\t'
              << v.design.node_size_x[i] << '\t' << v.design.node_size_y[i] << '\t' << (i < size_t(v.design.num_movable)) << '\t'
              << unsigned(v.design.node_macro[i]) << '\n';
      }
      if (!nodes) {
        throw std::runtime_error("cannot write macro transparency node map");
      }
      control.observer_interval = std::gcd(prior_interval, options.macro_transparency.period);
      if (snapshot_start > 0) {
        control.observer_interval = std::gcd(control.observer_interval, snapshot_start);
      }
      control.observer = [&, prior_observer, prior_interval, cycle_end, snapshot_start](const dp::Design& physical, dp::PlacementStage stage, int iteration) {
        if (prior_observer && (stage != dp::PlacementStage::global_placement || iteration % prior_interval == 0 || iteration == control.max_iterations)) {
          prior_observer(physical, stage, iteration);
        }
        if (stage != dp::PlacementStage::global_placement || iteration < snapshot_start || iteration > cycle_end
            || (iteration - snapshot_start) % options.macro_transparency.period) {
          return;
        }
        // Local diagnostic format: native-endian doubles, all movable x then y;
        // node order and physical sizes are recorded once in nodes.tsv.
        std::ofstream positions(options.output_dir + "/macro_transparency/iteration" + std::to_string(iteration) + ".bin", std::ios::binary);
        const auto bytes = std::streamsize(physical.num_movable) * sizeof(double);
        positions.write(reinterpret_cast<const char*>(physical.node_x.data()), bytes);
        positions.write(reinterpret_cast<const char*>(physical.node_y.data()), bytes);
        if (!positions) {
          throw std::runtime_error("cannot write macro transparency positions");
        }
      };
    }
    if (final_timing && options.gp_observer && control.max_iterations > 0) {
      fs::create_directories(options.output_dir);
      const auto prior = control.observer;
      const int prior_interval = control.observer_interval;
      control.observer_interval = std::gcd(prior_interval, options.gp_observer_interval);
      int last_observed = -1;
      // Keep duplicate-suppression state alive with the callback itself.
      control.observer = [&, prior, prior_interval, last_observed, rc_cache = options.gp_observer_rc_reuse ? std::make_shared<Rc_cache>() : nullptr](
                             const dp::Design& physical, dp::PlacementStage stage, int iteration) mutable {
        if (prior && (stage != dp::PlacementStage::global_placement || iteration % prior_interval == 0 || iteration == control.max_iterations)) {
          prior(physical, stage, iteration);
        }
        if (stage != dp::PlacementStage::global_placement || iteration <= 0 || iteration % options.gp_observer_interval || iteration == last_observed) {
          return;
        }
        last_observed = iteration;
        auto view = v;
        view.design = physical;
        // Node handles share the private placement graph. Restore annotations
        // even if the observer throws to terminate a diagnostic run.
        Scoped_poses restore;
        restore.poses.reserve(view.cells.size());
        for (size_t i = 0; i < view.cells.size(); ++i) {
          auto& cell = view.cells[i];
          const auto attr = cell.node.attr(attrs::place);
          restore.poses.emplace_back(cell.node, attr.has() ? std::optional<Ann_place>(attr.get()) : std::nullopt);
          cell.place.x = std::llround(physical.node_x[i]);
          cell.place.y = std::llround(physical.node_y[i]);
          cell.node.attr(attrs::place).set(cell.place);
        }
        Result checkpoint;
        checkpoint.prects = v.prects;
        checkpoint.graph = result.graph;
        checkpoint.fp_library = result.fp_library;
        checkpoint.net_weights = v.weights;
        snapshot_frame(checkpoint.floorplan, view);
        Rc_reuse_stats reuse;
        checkpoint.parasitics = estimate_partial_rc(view, tech, options, &checkpoint.pin_locations, rc_cache.get(), &reuse);
        if (options.gp_observer_rc_verify) {
          ph::Pin_locations fresh_locations;
          const auto fresh = estimate_partial_rc(view, tech, options, &fresh_locations);
          if (fresh->nets != checkpoint.parasitics->nets || fresh->identity != checkpoint.parasitics->identity
              || fresh->approximate != checkpoint.parasitics->approximate || fresh_locations != checkpoint.pin_locations) {
            throw std::runtime_error("reused checkpoint RC differs from fresh full construction");
          }
        }
        record_poses(*checkpoint.parasitics, view);
        Gp_observation sample;
        if (rc_cache) {
          sample.rc_reuse = reuse;
          sample.rc_reuse_verified = options.gp_observer_rc_verify;
        }
        sample.iteration = iteration;
        sample.hpwl_um = dp::hpwl(physical) / tech.dbu;
        sample.density_overflow = dp::density_overflow(physical, options.bins, options.bins, options.density);
        sample.macro_scale = options.vanished_memory ? dp::vanished_memory_scale(iteration, options.vanished_memory_initial_scale,
                                                                                 options.vanished_memory_growth_iterations, options.vanished_memory_start)
                                                     : (dp::macro_transparent(options.macro_transparency, iteration - 1) ? 0 : 1);
        dp::RudyOptions routing;
        routing.bins_x = routing.bins_y = route_grid_bins(control.auxiliary_bins, options.bins);
        routing.horizontal_capacity = control.route_capacity_h;
        routing.vertical_capacity = control.route_capacity_v;
        routing.macro_blockages = routing.pin_access = true;
        routing.model = dp::RudyModel::rsmt;
        routing.degree = control.route.degree;
        routing.accuracy = control.route.accuracy;
        routing.initialize = control.route_initialize;
        const auto opaque = dp::rudy(physical, routing);
        routing.fixed_macro_scale = sample.macro_scale;
        const auto effective = sample.macro_scale == 1 ? opaque : dp::rudy(physical, routing);
        sample.route_overflow = effective.overflow;
        sample.opaque_route_overflow = opaque.overflow;
        sample.route_peak = effective.max_utilization;
        sample.opaque_route_peak = opaque.max_utilization;
        sample.unroutable_nets = effective.unroutable_nets;
        sample.opaque_unroutable_nets = opaque.unroutable_nets;
        sample.blocked_pins = effective.blocked_pins;
        sample.opaque_blocked_pins = opaque.blocked_pins;
        options.gp_observer(checkpoint, sample);
      };
    }
#if defined(DREAMPLACE_NATIVE_PIN_TIMING_API)
    if (final_timing && options.native_gp_timing) {
      fs::create_directories(options.output_dir);
      if (control.checkpoint) {
        throw std::invalid_argument("native GP timing cannot share a legacy checkpoint");
      }
      const auto& config = *options.native_gp_timing;
      if (options.native_gp_buffering
          && (options.native_gp_buffering->native_units_per_um != double(tech.dbu) || options.native_gp_buffering->site_dbu_per_um != double(tech.dbu))) {
        throw std::invalid_argument("joint native checkpoint units differ from technology DBU");
      }
      if (config.start >= control.max_iterations) {
        throw std::invalid_argument("native GP timing start exceeds the fixed GP budget");
      }
      if (options.native_gp_buffering && options.native_gp_buffering->start >= control.max_iterations) {
        throw std::invalid_argument("joint native buffering starts beyond the fixed GP budget");
      }
      const auto wire = options.signal_wire(tech);
      auto session = native_session
          = std::make_shared<timeclosure::Gp_timing_session>(*result.graph, config, Rc_policy{per_um(wire), double(tech.dbu), wire.source});
      // Bind every weighted timing sink to its physical pin and net driver;
      // native timing names physical pins as a top port or instance:pin.
      const auto bind_weights = [](const std::vector<Endpoint>& pins, const dp::Design& physical, const std::map<std::string, timeclosure::Pin_weight>& weights,
                                   dp::PinTiming& timing, const std::string& what) {
        timing.driver.assign(physical.pin2node.size(), -1);
        timing.weight.assign(physical.pin2node.size(), 0);
        size_t matched = 0;
        for (size_t p = 0; p < pins.size(); ++p) {
          const auto found = weights.find(pins[p].label());
          if (found == weights.end()) {
            continue;
          }
          const int net = physical.pin2net[p], driver = physical.flat_net2pin[physical.flat_net2pin_start[net]];
          if (found->second.driver != pins[driver].label()) {
            throw std::invalid_argument(what + " driver differs from physical net");
          }
          timing.driver[p] = driver;
          timing.weight[p] = found->second.weight;
          ++matched;
        }
        if (matched != weights.size()) {
          throw std::invalid_argument(what + " pins lack exact physical binding");
        }
        return matched;
      };
      if (config.legal_output_guard) {
        bool legal = false;
        try {
          auto reference = v;
          reference.fp = *imported_frame;
          std::map<std::string, const ph::Component*> original;
          for (const auto& cell : imported_frame->components) {
            original.emplace(cell.name, &cell);
          }
          reference.fp.components.clear();
          reference.terminal.clear();
          for (auto& cell : reference.cells) {
            const auto old = original.find(cell.name);
            if (old == original.end() || old->second->macro != cell.macro) {
              throw std::invalid_argument("native legal reference must preserve every signal instance/master: " + cell.name);
            }
            const auto width = cell.place.width, height = cell.place.height;
            cell.place = old->second->place;
            cell.place.width = width;
            cell.place.height = height;
            reference.fp.components.push_back({cell.name, cell.macro, cell.place});
          }
          check_legality(tech, reference.fp, options);
          legal = true;
          make_arrays(reference, tech);
          ph::Pin_locations locations;
          const auto rc = estimate_partial_rc(reference, tech, options, &locations, nullptr, nullptr, false);
          const double period = session->set_legal_reference(*rc, true);
          write_legal_acceptance({.reference_period_ps = period, .reason = "final output not evaluated"}, false, true);
        } catch (const std::exception& error) {
          write_legal_acceptance({.reason = error.what()}, false, legal);
          throw;
        }
      }
      if (config.startup_coefficient > 0) {
        const auto begin = std::chrono::steady_clock::now();
        ph::Pin_locations locations;
        const auto rc = estimate_partial_rc(v, tech, options, &locations, nullptr, nullptr, false);
        const auto initial = session->startup_weights(*rc);
        dp::PinTiming bias;
        bias.coefficient = config.startup_coefficient;
        const size_t matched = bind_weights(v.pins, v.design, initial.weights.pins, bias, "startup timing");
        if (initial.supported) {
          v.design.pin_timing = std::move(bias);
        }
        std::ofstream report(options.output_dir + "/native_gp_startup.json");
        rapidjson::StringBuffer startup_json;
        rapidjson::Writer<rapidjson::StringBuffer> startup_writer(startup_json);
        startup_writer.StartObject();
        startup_writer.Key("coefficient");
        startup_writer.Double(config.startup_coefficient);
        startup_writer.Key("path_fraction");
        startup_writer.Double(config.startup_path_fraction);
        startup_writer.Key("supported");
        startup_writer.Bool(initial.supported);
        startup_writer.Key("reason");
        startup_writer.String(initial.reason.c_str());
        startup_writer.Key("driver_fit_failures");
        startup_writer.Uint64(initial.driver_fit_failures);
        startup_writer.Key("endpoints");
        startup_writer.Uint64(initial.endpoints);
        startup_writer.Key("selected_paths");
        startup_writer.Uint64(initial.selected);
        startup_writer.Key("weighted_pins");
        startup_writer.Uint64(matched);
        startup_writer.Key("seconds");
        startup_writer.Double(std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count());
        startup_writer.Key("rc_model");
        startup_writer.String("mean_wire_technology_prior");
        startup_writer.Key("mean_source");
        startup_writer.String(config.startup_average_wire_um ? "explicit_prior" : "current_wire_average");
        startup_writer.Key("mean_branch_length_um");
        if (initial.mean_branch_length_um) {
          startup_writer.Double(*initial.mean_branch_length_um);
        } else {
          startup_writer.Null();
        }
        startup_writer.Key("fixed_until_native_feedback");
        startup_writer.Bool(true);
        startup_writer.EndObject();
        report << startup_json.GetString() << '\n';
        if (!report) {
          throw std::runtime_error("cannot write native startup timing report");
        }
      }
      auto rc_cache = std::make_shared<Rc_cache>();
      auto trace = std::make_shared<std::ofstream>(options.output_dir + "/native_gp_timing.jsonl");
      if (!*trace) {
        throw std::runtime_error("cannot create native GP timing trace");
      }
#if DREAMPLACE_NATIVE_PIN_TIMING_API >= 2
      control.checkpoint_rollback = config.continuing_rollback;
#else
      if (config.continuing_rollback || config.maximum_density_overflow) {
        throw std::invalid_argument("native GP rollback/density guards require the typed checkpoint transaction API");
      }
#endif
      control.checkpoint_interval = config.interval;
      control.checkpoint_start = config.start;
      control.checkpoint_final = true;
      const auto first = std::max<int64_t>(1, (int64_t(config.start) + config.interval - 1) / config.interval) * config.interval;
      control.min_iterations = std::max(control.min_iterations, int(std::min<int64_t>(control.max_iterations, first)));
      auto buffering_state = std::make_shared<std::optional<buffering::Checkpoint_state>>();
      control.checkpoint = [&, session, rc_cache, trace, buffering_state, bind_weights](const dp::Design& physical, int iteration) {
        auto view = v;
        view.design = physical;
        ph::Pin_locations locations;
        const auto rc = estimate_partial_rc(view, tech, options, &locations, rc_cache.get(), nullptr, false);
        if (options.native_gp_buffering) {
          for (size_t i = 0; i < view.cells.size(); ++i) {
            auto& cell = view.cells[i];
            cell.place.x = std::llround(physical.node_x[i]);
            cell.place.y = std::llround(physical.node_y[i]);
            cell.place.width = std::llround(physical.node_size_x[i]);
            cell.place.height = std::llround(physical.node_size_y[i]);
            rc->cells.push_back(
                {cell.name, cell.place.x, cell.place.y, static_cast<unsigned>(cell.place.orientation), cell.macro, cell.place.width, cell.place.height});
          }
          for (const auto& t : view.fp.terminals) {
            const auto p = locations.find(t.name);
            rc->terminals.push_back(
                {t.name, p == locations.end() ? t.x : std::llround(p->second.first), p == locations.end() ? t.y : std::llround(p->second.second)});
          }
        }
        double density = dp::density_overflow(physical, options.bins, options.bins, options.density);
#if DREAMPLACE_NATIVE_DENSITY_RESERVATION_API >= 2
        if (options.native_gp_buffering && !physical.density_reservations.empty())
          density = dp::reservation_density_overflow(physical, options.bins, options.bins, options.density);
#endif
        dp::PinTiming weights;
        size_t matched = 0;
        std::optional<buffering::Checkpoint_result> combined;
        const auto prepare = [&](const late::Result& fresh_timing, const timeclosure::Pin_weights& fresh_weights) {
          weights.coefficient = options.native_gp_timing->coefficient;
          matched = bind_weights(view.pins, physical, fresh_weights.pins, weights, "native timing");

#if DREAMPLACE_NATIVE_DENSITY_RESERVATION_API >= 1 && DREAMPLACE_NATIVE_PIN_TIMING_API >= 3
          if (options.native_gp_buffering && !options.mutation_policy().no_buffer_edits && iteration >= options.native_gp_buffering->start) {
            if (control.vanished_memory && iteration < control.vanished_memory_start + control.vanished_memory_growth_iterations) {
              throw std::invalid_argument("joint reservation refresh requires full macro exclusion");
            }
            std::map<std::string, int> drivers;
            for (size_t n = 0; n < physical.net_weights.size(); ++n) {
              if (physical.flat_net2pin_start[n] == physical.flat_net2pin_start[n + 1])
                continue;
              const int p = physical.flat_net2pin[physical.flat_net2pin_start[n]];
              drivers.emplace(view.pins[p].label(), p);
            }
            const buffering::Checkpoint_input input{
                physical, fresh_timing, fresh_weights, *rc, locations, iteration, buffering_state->has_value() ? &buffering_state->value() : nullptr};
            const auto problem = options.native_gp_buffering->generate(input);
            for (const auto& [instance_name, node] : problem.materialized) {
              if (node < 0 || size_t(node) >= view.cells.size() || view.cells[node].name != instance_name)
                throw std::invalid_argument("materialized checkpoint binding differs from actual physical instance identity");
            }
            combined = buffering::prepare_checkpoint(input, problem, *buffering_state, *config.models, weights, drivers, config.driver,
                                                     *options.native_gp_buffering);
            if (!combined->supported_api)
              throw std::invalid_argument("joint checkpoint unavailable on this native runtime");
            weights = combined->forces.timing;
          }
#else
          (void)fresh_timing;
#endif
        };
        try {
          const auto feedback = session->update(
              *rc, locations, iteration, density,
              [&](const auto& rejected) {
                const auto suffix = rejected.attempt ? "_attempt_" + std::to_string(rejected.attempt) : "";
                timeclosure::write_gp_timing_rejection(options.output_dir + "/native_gp_rejected_" + std::to_string(iteration) + suffix, rejected, *rc,
                                                       locations, iteration, density);
              },
              prepare);
          if (feedback.recalibrated_after_mismatch) {
            rapidjson::StringBuffer buffer;
            rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
            json.StartObject();
            json.Key("iteration");
            json.Int(iteration);
            json.Key("extra_native_evaluations");
            json.Uint(1);
            json.Key("comparison_gates_pass");
            json.Bool(true);
            json.Key("supported_coverage_pass");
            json.Bool(true);
            json.Key("calibrated_nets");
            json.Uint64(feedback.calibration.calibrated);
            json.Key("reused_nets");
            json.Uint64(feedback.calibration.reused);
            json.Key("hard_period_rollback");
            json.Bool(feedback.rollback);
            json.Key("calibration_committed");
            json.Bool(!feedback.rollback);
            json.Key("reference_period_ps");
            json.Double(feedback.reference_period_ps.value());
            json.Key("continuous_period_ps");
            json.Double(feedback.continuous_period_ps.value());
            json.Key("accepted_for_optimization");
            json.Bool(false);
            json.EndObject();
            std::ofstream report(options.output_dir + "/native_gp_recalibration.jsonl", std::ios::app);
            report << buffer.GetString() << '\n';
            if (!report) {
              throw std::runtime_error("cannot write native GP recalibration trace");
            }
          }
#if DREAMPLACE_NATIVE_PIN_TIMING_API >= 2
          if (feedback.rollback || feedback.deferred) {
            rapidjson::StringBuffer buffer;
            rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
            json.StartObject();
            json.Key("iteration");
            json.Int(iteration);
            json.Key("rollback");
            json.Bool(feedback.rollback);
            json.Key("deferred");
            json.Bool(feedback.deferred);
            json.Key("reason");
            json.String(feedback.reason.c_str());
            json.Key("reference_period_ps");
            if (feedback.reference_period_ps)
              json.Double(*feedback.reference_period_ps);
            else
              json.Null();
            json.Key("retained_period_ps");
            if (feedback.rollback)
              json.Double(feedback.retained_period_ps);
            else
              json.Null();
            json.Key("temperature_fraction");
            json.Double(feedback.temperature_fraction);
            json.Key("density_overflow");
            json.Double(density);
            json.Key("accepted_for_optimization");
            json.Bool(false);
            json.EndObject();
            *trace << buffer.GetString() << '\n';
            trace->flush();
            if (!*trace)
              throw std::runtime_error("cannot write native GP transaction trace");
            dp::GpUpdate update;
            if (feedback.rollback)
              update.action = dp::GpCheckpointAction::restore;
            return update;
          }
#endif
          *trace << std::format(
              R"({{"iteration":{},"reference_period_ps":{},"continuous_period_ps":{},"retained_period_ps":{},"temperature_fraction":{},"weighted_pins":{},"removed_pins":{},"related_output_path_arcs":{},"density_overflow":{},"calibrated_nets":{},"reused_nets":{},"prior_force_active":{},"accepted_for_optimization":false}})",
              iteration, feedback.reference_period_ps.value(), feedback.continuous_period_ps.value(), feedback.retained_period_ps,
              feedback.temperature_fraction, matched, feedback.weights.removed, feedback.weights.related_output_path_arcs, density,
              feedback.calibration.calibrated, feedback.calibration.reused, physical.pin_timing && physical.pin_timing->enabled())
                 << '\n';
          trace->flush();
          if (!*trace) {
            throw std::runtime_error("cannot write native GP timing trace");
          }
          dp::GpUpdate update;
          update.pin_timing = std::move(weights);
#if DREAMPLACE_NATIVE_DENSITY_RESERVATION_API >= 1 && DREAMPLACE_NATIVE_PIN_TIMING_API >= 3
          if (combined) {
            update.density_reservations = combined->density.proposal.footprints;
            rapidjson::StringBuffer buffer;
            rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
            json.StartObject();
            json.Key("iteration");
            json.Int(iteration);
            json.Key("critical_nets");
            json.Uint64(combined->critical_nets);
            json.Key("window_nets");
            json.Uint64(combined->window_nets);
            json.Key("outside_nets");
            json.Uint64(combined->outside_nets);
            json.Key("missing_contexts");
            json.Uint64(combined->missing_contexts);
            json.Key("virtual_buffers");
            json.Uint64(combined->density.virtual_buffers);
            json.Key("reserved_area_um2");
            json.Double(combined->density.virtual_area / tech.dbu / tech.dbu);
            json.Key("gap_pulls");
            json.Uint64(combined->forces.applied);
            json.Key("unbound_pulls");
            json.Uint64(combined->forces.unbound_driver);
            json.Key("virtual_driver_pulls");
            json.Uint64(combined->forces.virtual_driver);
            json.Key("input_search_complete");
            json.Bool(combined->negotiation->input_search_complete);
            json.Key("graph_edits");
            json.Bool(false);
            json.Key("accepted_for_optimization");
            json.Bool(false);
            json.EndObject();
            std::ofstream journal(options.output_dir + "/native_gp_buffering.jsonl", std::ios::app);
            journal << buffer.GetString() << '\n';
            if (!journal)
              throw std::runtime_error("cannot write joint native checkpoint trace");
            *buffering_state = std::move(combined->proposal);
          }
#endif
#if DREAMPLACE_NATIVE_PIN_TIMING_API >= 2
          if (options.native_gp_timing->continuing_rollback) {
            update.action = dp::GpCheckpointAction::retain;
          }
#endif
          return update;
        } catch (const std::exception& error) {
          rapidjson::StringBuffer buffer;
          rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
          json.StartObject();
          json.Key("iteration");
          json.Int(iteration);
          json.Key("rejected");
          json.Bool(true);
          json.Key("reason");
          json.String(error.what());
          json.Key("accepted_for_optimization");
          json.Bool(false);
          json.EndObject();
          *trace << buffer.GetString() << '\n';
          trace->flush();
          throw;
        }
      };
      if (config.legalize_timing_enabled()) {
        const auto prior = control.before_legalize;
        const auto strength = config.legalization;
        const auto driver = config.driver;
        control.before_legalize = [&, session, prior, strength, driver](dp::Design& physical) {
          if (prior) {
            prior(physical);
          }
          const auto started = std::chrono::steady_clock::now();
          auto view = v;
          view.design = physical;
          ph::Pin_locations locations;
          const auto rc = estimate_partial_rc(view, tech, options, &locations);
          const auto fresh = session->legalization_weights(*rc);
          timeclosure::Legalization_binding binding;
          binding.nodes = physical.node_x.size();
          binding.movable = physical.num_movable;
          binding.node_weights = physical.node_legalize_weights;
          binding.net_weights = physical.net_weights;
          if (view.pins.size() != physical.pin2node.size()) {
            throw std::invalid_argument("native legalization physical pin census differs");
          }
          for (size_t pin = 0; pin < view.pins.size(); ++pin) {
            binding.pins.push_back({view.pins[pin].label(), size_t(physical.pin2node[pin]), size_t(physical.pin2net[pin])});
          }
          for (size_t net = 0; net + 1 < physical.flat_net2pin_start.size(); ++net) {
            const auto begin = physical.flat_net2pin_start.at(net);
            if (begin == physical.flat_net2pin_start.at(net + 1)) {
              throw std::invalid_argument("native legalization net has no physical driver");
            }
            binding.drivers.push_back(physical.flat_net2pin.at(begin));
          }
          auto priorities = timeclosure::legalization_priorities(binding, fresh.weights, strength);
          std::ofstream cells(options.output_dir + "/native_legalize_cells.tsv");
          cells << "node\tcell\tcriticality\tweight\tgp_x_dbu\tgp_y_dbu\n" << std::setprecision(17);
          for (size_t i = 0; i < v.cells.size(); ++i) {
            const double weight = priorities.node_weights.empty() ? 1 : priorities.node_weights.at(i);
            cells << i << '\t' << v.cells[i].name << '\t' << priorities.node_criticality.at(i) << '\t' << weight << '\t' << physical.node_x.at(i) << '\t'
                  << physical.node_y.at(i) << '\n';
          }
          std::ofstream nets(options.output_dir + "/native_legalize_nets.tsv");
          nets << "net\tdriver\tcriticality\tbase_weight\tweight\n" << std::setprecision(17);
          for (size_t i = 0; i < binding.drivers.size(); ++i) {
            const double base_weight = binding.net_weights.empty() ? 1 : binding.net_weights[i];
            const double weight = priorities.net_weights.empty() ? 1 : priorities.net_weights[i];
            nets << i << '\t' << binding.pins[binding.drivers[i]].name << '\t' << priorities.net_criticality[i] << '\t' << base_weight << '\t' << weight
                 << '\n';
          }
          rapidjson::StringBuffer buffer;
          rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
          json.StartObject();
          json.Key("stage");
          json.String("fresh_retained_gp_before_legalization");
          json.Key("period_ps");
          json.Double(fresh.period_ps);
          json.Key("weighted_pins");
          json.Uint64(priorities.weighted_pins);
          json.Key("protected_movable");
          json.Uint64(priorities.protected_movable);
          json.Key("protected_nets");
          json.Uint64(priorities.protected_nets);
          json.Key("displacement_strength");
          json.Double(strength.displacement);
          json.Key("net_strength");
          json.Double(strength.net);
          json.Key("gp_history_updated");
          json.Bool(false);
          json.Key("extra_gp_iterations");
          json.Int(0);
          json.Key("characterized_driver_boundary");
          json.Bool(driver.characterized_boundary);
          json.Key("bounded_driver_boundary");
          json.Bool(driver.bounded_boundary);
          json.Key("timing_seconds");
          json.Double(std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
          json.Key("accepted_for_optimization");
          json.Bool(false);
          json.EndObject();
          std::ofstream report(options.output_dir + "/native_legalize_timing.json");
          report << buffer.GetString() << '\n';
          if (!cells || !nets || !report) {
            throw std::runtime_error("cannot write native legalization priorities");
          }
          physical.node_legalize_weights = std::move(priorities.node_weights);
          physical.net_weights = std::move(priorities.net_weights);
          if (strength.displacement > 0) {
            physical.node_legalize_anchor_x = physical.node_x;
            physical.node_legalize_anchor_y = physical.node_y;
          }
        };
        const auto previous_observer = control.observer;
        control.observer = [&, session, previous_observer](const dp::Design& physical, dp::PlacementStage stage, int iteration) {
          if (previous_observer) {
            previous_observer(physical, stage, iteration);
          }
          if (stage != dp::PlacementStage::legalization && stage != dp::PlacementStage::detailed_placement) {
            return;
          }
          const auto started = std::chrono::steady_clock::now();
          auto view = v;
          view.design = physical;
          ph::Pin_locations locations;
          const auto rc = estimate_partial_rc(view, tech, options, &locations);
          const bool legal = dp::is_legal(physical);
          const auto observed = session->check_legal_output(*rc, legal);
          rapidjson::StringBuffer buffer;
          rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
          json.StartObject();
          json.Key("stage");
          json.String(stage == dp::PlacementStage::legalization ? "legalization" : "detail");
          json.Key("iteration");
          json.Int(iteration);
          json.Key("legal");
          json.Bool(legal);
          json.Key("period_ps");
          if (observed.candidate_period_ps) {
            json.Double(*observed.candidate_period_ps);
          } else {
            json.Null();
          }
          json.Key("reference_period_ps");
          json.Double(observed.reference_period_ps.value());
          json.Key("native_nonregression_pass");
          json.Bool(observed.passed());
          json.Key("reason");
          json.String(observed.reason.c_str());
          json.Key("supported_gp_updates");
          json.Uint64(observed.supported_gp_updates);
          json.Key("response_interval_complete");
          json.Bool(observed.response_interval_complete);
          json.Key("gp_history_updated");
          json.Bool(false);
          json.Key("extra_gp_iterations");
          json.Int(0);
          json.Key("timing_seconds");
          json.Double(std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
          json.Key("accepted_for_optimization");
          json.Bool(false);
          json.EndObject();
          std::ofstream report(options.output_dir + "/native_legalize_stages.jsonl",
                               stage == dp::PlacementStage::legalization ? std::ios::trunc : std::ios::app);
          report << buffer.GetString() << '\n';
          if (!report) {
            throw std::runtime_error("cannot write native legalization stage timing");
          }
        };
      }
    }
#endif
    std::optional<Cell_jump> cell_jump;
    if (final_timing && options.cell_jump.depth > 1) {
      std::vector<int> jump_macros;
      for (int i = v.design.num_movable; i < int(v.cells.size()); ++i) {
        if (v.design.node_macro[i] && !v.cells[i].name.starts_with("__lhd_frame_mask_")) {
          jump_macros.push_back(i);
        }
      }
      cell_jump.emplace(options.cell_jump, std::move(jump_macros));
      control.movable_interval = std::gcd(options.cell_jump.settle, options.cell_jump.interval);
      if (!control.checkpoint) {
        control.min_iterations = std::max(control.min_iterations, int(options.cell_jump.settle + (options.cell_jump.depth - 2) * options.cell_jump.interval
                                                                      + std::max(options.cell_jump.interval, options.cell_jump.fix_period + 1)));
        if (control.min_iterations > control.max_iterations) {
          throw std::invalid_argument("cell_jump iteration budget must include the requested depth and settling interval");
        }
      }
      control.movable_update = [&](const dp::Design& snapshot, int iteration) {
        if (final_gp_timing_started) {
          return std::vector<dp::MovablePosition>{};
        }
        const auto previous_samples = cell_jump->samples().size();
        auto moves = cell_jump->update(snapshot, iteration);
        if (cell_jump->samples().size() != previous_samples) {
          const auto& s = cell_jump->samples().back();
          fs::create_directories(options.output_dir);
          std::ofstream report(options.output_dir + "/cell_jump.jsonl", previous_samples ? std::ios::app : std::ios::trunc);
          report << std::format(
              R"({{"iteration":{},"depth":{},"roots":{},"candidates":{},"crossing_cells":{},"moved":{},"unavailable":{},"crossing_edges_before":{},"crossing_edges_after":{},"total_displacement_um":{},"maximum_displacement_um":{}}})",
              s.iteration, s.depth, s.roots, s.candidates, s.crossing_cells, s.moved, s.unavailable, s.crossing_edges_before, s.crossing_edges_after,
              s.total_displacement / tech.dbu, s.maximum_displacement / tech.dbu)
                 << '\n';
          std::ofstream detail(options.output_dir + "/cell_jump_moves.tsv", previous_samples ? std::ios::app : std::ios::trunc);
          if (!previous_samples) {
            detail << "iteration\tdepth\tcell\told_x_dbu\told_y_dbu\tx_dbu\ty_dbu\tfix_period\n";
          }
          for (const auto& move : moves) {
            detail << std::setprecision(17) << iteration << '\t' << s.depth << '\t' << v.cells[move.node].name << '\t' << snapshot.node_x[move.node] << '\t'
                   << snapshot.node_y[move.node] << '\t' << move.x << '\t' << move.y << '\t' << move.fix_iterations << '\n';
          }
          if (!report || !detail) {
            throw std::runtime_error("cannot write cell_jump diagnostics");
          }
        }
        return moves;
      };
    }
    const bool installed_leaves = control.max_iterations == 0 && options.has_physical_clock_tree() && options.legroute && options.legroute_plan.rounds > 0;
    std::function<void()> install_leaf_centroids;  // runs once the authored centroids are bound, after the placement hints
    bool leaf_centroids = false;
    if (final_timing && options.clock_leaf_pull > 0 && (control.max_iterations > 0 || installed_leaves)) {
      leaf_centroids = true;
      const auto& cells = options.technology().cells;
      std::map<Name, Name> clock_pins;
      std::set<Name> gate_cells;
      for (const auto* family : {&cells.dffs, &cells.async_dffs}) {
        for (const auto& flop : *family) {
          clock_pins.emplace(flop.name, flop.clk_pin);
        }
      }
      for (const auto& gate : cells.icgs) {
        gate_cells.emplace(gate.name);
      }
      auto clock_library = options.technology().clock_library();
      auto model = std::make_shared<Clock_planning_model>(clock_planning_model(options, *clock_library, v.fp, placement_wire_rc(v, v.design, tech, options)));
      auto homes = std::make_shared<Clock_chunk_homes>(options.accepted_chunk_plan);
      // Each round regroups the leaves as generated centroids. An authored centroid keeps its members: a flop it owns is left
      // out of the generated group, and a generated group that a hand edit adopted is no longer replaced.
      using Group_fn = std::function<std::vector<dp::CohesionGroup>(const dp::Design&, int)>;
      auto make_groups = [&, clock_library, model, homes, clocks = std::move(clock_pins), gates = std::move(gate_cells), installed_leaves, first = true](
                             const dp::Design& current, int iteration) mutable {
        auto plan = plan_clock_groups(v, current, options, *model, *clock_library, *homes, clocks, gates, installed_leaves, centroid_stage->clock_nodes);
        const auto dropped
            = centroid_stage->set.replace_generated("pcrs", std::move(plan.centroids), [&](const std::string& name) { return centroid_stage->resolve(name); });
        auto groups = centroid_stage->groups(current);
        fs::create_directories(options.output_dir);
        std::ofstream report(options.output_dir + "/pcrs_clock_clusters.jsonl", first ? std::ios::trunc : std::ios::app);
        size_t authored = 0;
        for (const auto& c : centroid_stage->set.items()) {
          authored += !c.generated;
        }
        report << std::format(
            R"({{"iteration":{},"groups":{},"members":{},"gate_members":{},"fork_pairs":{},"authored_centroids":{},"dropped":{},"cohesion_groups":{},"installed_leaves":{},"infeasible_domains":{},"star_um":{},"size_lt6":{},"size_6_30":{},"size_gt30":{},"merged":{},"reach_dropped":{},"shed":{}}})",
            iteration, plan.leaves, plan.members, plan.gate_members, plan.fork_pairs, authored, dropped.size(), groups.size(), installed_leaves,
            plan.infeasible, plan.star_um, plan.size_bands[0], plan.size_bands[1], plan.size_bands[2], plan.refine.merged, plan.refine.reach_dropped,
            plan.refine.shed)
               << '\n';
        if (!report) {
          throw std::runtime_error("cannot write PCRS clock centroid report");
        }
        first = false;
        return groups;
      };
      const auto groups_fn = std::make_shared<Group_fn>(std::move(make_groups));
      if (installed_leaves) {
        install_leaf_centroids = [&, groups_fn] { v.design.cohesion_groups = (*groups_fn)(v.design, 0); };
      }
      const auto prior = control.checkpoint;
      if (!installed_leaves || prior) {
        if (!prior || control.checkpoint_interval <= 0) {
          control.checkpoint_interval = std::max(12, control.max_iterations / 8);
        }
        control.checkpoint = [prior, groups_fn](const dp::Design& snapshot, int iteration) mutable {
          auto update = prior ? prior(snapshot, iteration) : dp::GpUpdate{};
          if (iteration > 0 && update.action != dp::GpCheckpointAction::restore) {
            if (update.replacement) {
              update.replacement->cohesion_groups = (*groups_fn)(*update.replacement, iteration);
            } else {
              update.cohesion_groups = (*groups_fn)(snapshot, iteration);
            }
          }
          return update;
        };
      }
    }
    std::optional<Macro_anchor> macro_anchor;
    // anchor_final_override refers to macro_anchor: clear it whenever this scope ends.
    const auto anchor_override_guard
        = std::unique_ptr<void, std::function<void(void*)>>(reinterpret_cast<void*>(1), [&](void*) { anchor_final_override = nullptr; });
    // Movable hard macros (soft blocks and placement masks are not native macros), as node ids of v.design.
    const auto anchored_macros = [&] {
      std::vector<int> ids;
      for (int i = 0; i < v.design.num_movable; ++i) {
        if (!v.design.node_macro.empty() && v.design.node_macro[i] && v.design.placement_mask(i) == dp::PlacementMask::none) {
          ids.push_back(i);
        }
      }
      return ids;
    };
    if (options.macro_anchor.enabled && movable_macros) {
      auto anchored = anchored_macros();
      if (!anchored.empty()) {
        Native_target_config target;
        target.bins_x = target.bins_y = control.auxiliary_bins ? control.auxiliary_bins : control.bins_x;
        target.macro_snap = control.macro_snap;
        target.macro_snap_regular = control.macro_snap_regular;
        target.macro_snap_options = control.macro_snap_options;
        target.macro_snap_tolerance = control.macro_snap_tolerance;
        target.macro_snap_weight = control.macro_snap_weight;
        // The stage's own end-of-plan chain (edge snap, track snap, later passes); its counters describe only the
        // final hard pass, so target runs restore them.
        target.after_macro_legalize = [&, after = control.after_macro_legalize](dp::Design& physical, bool late) {
          const auto counters = std::tuple{v.edge_snap_moved, v.edge_snap_moves, v.edge_snap_distance};
          const auto pdn = std::pair{v.pdn_alignments, v.pdn_fallbacks};
          const auto dead = v.dead_space_collapse;
          anchor_skip_dead_space = !late;
          const auto restore = [&] {
            anchor_skip_dead_space = false;
            std::tie(v.edge_snap_moved, v.edge_snap_moves, v.edge_snap_distance) = counters;
            std::tie(v.pdn_alignments, v.pdn_fallbacks) = pdn;
            v.dead_space_collapse = dead;
          };
          try {
            if (after) {
              after(physical);
            }
          } catch (...) {
            restore();
            throw;
          }
          restore();
        };
        auto anchor_policy = options.macro_anchor;
        anchor_policy.dbu_per_um = tech.dbu;
        anchor_policy.channel_x = v.channel_x;
        anchor_policy.channel_y = v.channel_y;
        if (!options.macro_dead_space || !options.macro_dead_space->collapse) {
          anchor_policy.dead_space_refreshes = 0;  // no late pass to run: every refresh is comparable
        }
        macro_anchor.emplace(anchor_policy, std::move(anchored), control.max_iterations, native_target_generator(std::move(target)),
                             options.output_dir.empty() ? std::string{} : options.output_dir + "/macro_anchor.json");
        const auto prior_progress = control.progress_observer;
        control.progress_observer = [&, prior_progress](const dp::GpSample& sample) {
          macro_anchor->observe_overflow(sample.overflow);
          if (prior_progress) {
            prior_progress(sample);
          }
        };
        control.macro_pull_interval = 1;
        control.macro_pull_after_density = false;
        control.macro_pull_settle_iterations = anchor_policy.settle;
        control.macro_pull_max_weight
            = std::max({1.0, anchor_policy.weight, anchor_policy.final_weight, anchor_policy.edge_weight, anchor_policy.random_weight});
        if (anchor_policy.inflate > 0) {
          control.macro_density_margin = [&](int) { return macro_anchor->density_margin(); };
        }
        control.macro_pull_update = [&](const dp::Design& snapshot, int iteration) { return macro_anchor->update(snapshot, iteration); };
        const auto prior = control.before_legalize;
        control.before_legalize = [&, prior](dp::Design& physical) {
          if (prior) {
            prior(physical);
          }
          macro_anchor->before_legalize(physical);
        };
        if (anchor_policy.final_targets) {
          anchor_final_override = [&](dp::Design& physical) { return macro_anchor->final_override(physical); };
        }
      }
    }
    const bool standalone_hints = !control.macro_pull_update || control.macro_pull_interval <= 0;
    if (!hint_scopes.empty() && (has_hints || options.gui)) {
      if (!placement_hints) {
        placement_hints.emplace(hint_input(), hint_design, hint_scopes, hint_objects(), tech.dbu);
        placement_hints->seed(v.design);
      }
      placement_hints->rebind(hint_objects());
      placement_hints->attach(control, hint_objects, bool(options.gui));
    }
    {
      // Centroid records: the authored ones from the hints, and the leaf groups PCRS regroups at each checkpoint, all compiled
      // to cohesion groups relative to one base coefficient so that color cohesion keeps its exact weight.
      auto& stage = *centroid_stage;
      stage.view = &v;
      stage.dbu = tech.dbu;
      stage.default_strength = options.centroid_strength;
      stage.base = options.cohesion > 0 ? options.cohesion : 1;
      stage.set = placement_hints ? placement_hints->centroids() : Centroid_set{};
      stage.by_name.clear();
      const bool has_authored = std::ranges::any_of(stage.set.items(), [](const Centroid& c) { return !c.generated; });
      stage.rebuild_clock();
      stage.fixed.assign(v.design.cohesion_groups.begin(),
                         v.design.cohesion_groups.begin() + static_cast<long>(std::min(v.color_groups, v.design.cohesion_groups.size())));
      if (final_timing && options.clock_gate_pull > 0 && control.max_iterations > 0 && !options.fp_place) {
        // The early gate pull: netlist groups, bound once for the whole final cell GP (the leaf pull regroups only its own).
        const auto& cells = options.technology().cells;
        std::map<Name, Name> clocks;
        std::set<Name> gates;
        for (const auto* family : {&cells.dffs, &cells.async_dffs}) {
          for (const auto& flop : *family) {
            clocks.emplace(flop.name, flop.clk_pin);
          }
        }
        for (const auto& gate : cells.icgs) {
          gates.emplace(gate.name);
        }
        auto gate_plan = plan_gate_groups(v, v.design, options, clocks, gates);
        const auto dropped = stage.set.replace_generated("gate", std::move(gate_plan.centroids), [&](const std::string& name) { return stage.resolve(name); });
        fs::create_directories(options.output_dir);
        std::ofstream report(options.output_dir + "/pcrs_gate_centroids.json");
        report << std::format(
            R"({{"gates":{},"members":{},"latches":{},"skipped":{},"skipped_flops":{},"dropped":{},"size_le8":{},"size_9_30":{},"size_31_100":{},"size_gt100":{},"strength":{},"max_flops":{}}})",
            gate_plan.gates, gate_plan.members, gate_plan.latches, gate_plan.skipped, gate_plan.skipped_flops, dropped.size(), gate_plan.size_bands[0],
            gate_plan.size_bands[1], gate_plan.size_bands[2], gate_plan.size_bands[3], options.clock_gate_pull, options.clock_gate_pull_max)
               << '\n';
        if (!report) {
          throw std::runtime_error("cannot write PCRS gate centroid report");
        }
      }
      if (install_leaf_centroids) {
        install_leaf_centroids();
      } else if (stage.active()) {
        v.design.cohesion_groups = stage.groups(v.design);
      }
      const bool gui_centroids = options.gui && !hint_scopes.empty();
      if (stage.active() || leaf_centroids || gui_centroids) {
        control.cohesion_weight = stage.base / tech.dbu;
        // PCRS leaf groups are a weak guide: they must not switch off the placer's best-sample, routing-plateau and adaptive
        // density features (a positive cohesion weight does, for an objective that those cannot measure). Authored centroids and
        // color cohesion are objectives and keep that behaviour.
        control.cohesion_auxiliary = !has_authored && !gui_centroids && options.cohesion <= 0;
      }
    }
    size_t plan_residual = 0;  // what the last measured legroute plan round left (Legroute_plan_report::residual)
    if (refinement_active && !terminal_active && !live_session) {
      const auto prior_progress = control.progress_observer;
      control.progress_observer = [&, prior_progress](const dp::GpSample& sample) {
        gp_density_weight = sample.density_weight;  // the latest GP density weight seeds the refinement
        if (prior_progress) {
          prior_progress(sample);
        }
      };
      const auto prior = control.before_legalize;
      control.before_legalize = [&, prior](dp::Design& physical) {
        refine_final_boundaries(physical);
        if (prior) {
          prior(physical);
        }
      };
    }
    bool zero_gp_snapshot_emitted = false;
    if (options.snapshots && control.max_iterations == 0) {
      const auto prior = control.before_legalize;
      const auto observer = control.observer;
      control.before_legalize = [prior, observer, &zero_gp_snapshot_emitted](dp::Design& physical) {
        if (!zero_gp_snapshot_emitted && observer) {
          observer(physical, dp::PlacementStage::global_placement, 0);
          zero_gp_snapshot_emitted = true;
        }
        if (prior) {
          prior(physical);
        }
      };
    }
    if (options.snapshots && defer_macro_cells && movable_macros && !options.macro_magnet.enabled) {
      // Read-only replay recording for the no-magnet macro-only comparison.
      // Keep the ordinary GP force state, stopping rules and legalization.
      macro_replay.emplace();
      macro_replay->layout = v.design.layout;
      macro_replay->target_density = control.target_density;
      macro_replay->options = options.macro_magnet;
      auto replay_control = control;
      // This recorder is diagnostic only. Native GP already delivers the
      // adaptive-control signal; delivering twice would reset its window.
      replay_control.macro_step_observer = nullptr;
      macro_replay_motion = std::make_shared<dp::detail::MagnetRuntime>(replay_control);
      const auto motion_observer = control.macro_motion_observer;
      control.macro_motion_observer = [motion = macro_replay_motion, motion_observer](const dp::Design& physical, const std::vector<double>& x,
                                                                                      const std::vector<double>& y, int iteration) {
        motion->observe(physical, x, y, iteration);
        if (motion_observer) {
          motion_observer(physical, x, y, iteration);
        }
      };
      const auto record = [&](const dp::Design& physical, int iteration, const char* event) {
        dp::MagnetFrame frame;
        frame.iteration = iteration;
        frame.event = event;
        for (size_t i = 0; i < physical.node_x.size(); ++i) {
          if (physical.node_macro.empty() || !physical.node_macro[i]) {
            continue;
          }
          frame.macros.push_back({int(i), physical.node_x[i], physical.node_y[i], physical.node_size_x[i], physical.node_size_y[i],
                                  physical.node_orientation.empty() ? dp::Orientation::N : physical.node_orientation[i], 0, i >= size_t(physical.num_movable)});
        }
        const dp::MagnetDensity density(physical, 64, 64);
        frame.bins_x = frame.bins_y = 64;
        frame.density = density.grid();
        macro_replay->frames.push_back(std::move(frame));
      };
      const auto observer = control.observer;
      control.observer_interval = 20;
      control.observer = [&, observer, record](const dp::Design& physical, dp::PlacementStage stage, int iteration) {
        record(physical, iteration, dp::stage_name(stage));
        if (observer) {
          observer(physical, stage, iteration);
        }
      };
      const auto checkpoint = control.checkpoint;
      if (checkpoint) {
        control.checkpoint = [&, checkpoint](const dp::Design& physical, int iteration) {
          auto update = checkpoint(physical, iteration);
          macro_replay->events.push_back({iteration, dp::MagnetEvent::timing});
          return update;
        };
      }
      const auto after_macro = control.after_macro_legalize;
      control.after_macro_legalize = [&, after_macro, record](dp::Design& physical) {
        if (after_macro) {
          after_macro(physical);
        }
        const int iteration = macro_replay->frames.empty() ? 0 : macro_replay->frames.back().iteration;
        record(physical, iteration, "snap");
        macro_replay->events.push_back({iteration, dp::MagnetEvent::snap});
      };
    }
    // No area is set aside here for the buffers that realization adds later. Fixed rectangles taken at this point
    // sit where the trees were before the seed and never follow the cells, and holding them took the cell-space
    // filler budget, which spread the cells over the core (several times the wirelength for a few um2 reserved).
    const auto filler_budget = relative_filler_budget(v.design, control);
    fs::create_directories(options.output_dir);
    {
      std::ofstream report(options.output_dir + "/virtual_filler_budget.json");
      report << std::format(
          R"({{"policy":"relative_whitespace_charge","fraction":{},"available_charge_area_um2":{},"requested_charge_area_um2":{},"nonmacro_area_um2":{}}})",
          filler_budget.fraction, filler_budget.available_area / tech.dbu / tech.dbu, filler_budget.requested_area / tech.dbu / tech.dbu,
          filler_budget.nonmacro_area / tech.dbu / tech.dbu);
      if (!report) {
        throw std::runtime_error("cannot write relative filler budget");
      }
    }
    // legroute's frame additions: the handoff taps and end caps (rows cut under macros), and the planned power grid
    // (obstacles, power nets and vias; the IO pins as the handoff exports them). Returns the routing profile.
    const auto add_handoff_taps = [&](ph::Floorplan& frame) {
      const auto& tap_master = tech_profile->tap_master;
      frame.rows = cut_handoff_rows(frame, tech, *tech_profile, options.legroute_options.exclusions_block_routing);
      auto caps = row_endcaps(frame, tech, tap_master);
      frame.components.insert(frame.components.end(), caps.begin(), caps.end());
      auto taps = row_taps(frame, tech, tap_master, std::llround(tech_profile->tap_distance * frame.dbu));
      frame.components.insert(frame.components.end(), taps.begin(), taps.end());
    };
    const auto legroute_power = [&](ph::Floorplan& frame, Legroute_power& power) -> const ph::Tech_profile* {
      const ph::Tech_profile* profile = nullptr;
      try {
        profile = &placement_tech_profile(tech, options);
      } catch (const std::invalid_argument&) {
        profile = nullptr;  // an unregistered technology: legroute takes the LEF routing stack
      }
      if (pg_profile) {
        auto grid = worker_supply ? apply_chunk_grid(tech, *worker_supply, frame, *pg_profile) : make_power_grid(tech, frame, *pg_profile);
        if (!options.io_layers.empty() || (profile && !profile->io_pin_layers[0].empty() && !profile->io_pin_layers[1].empty())) {
          for (auto& t : grid.terminals) {
            if (const auto it = options.stage_pin_status.find(t.name); it != options.stage_pin_status.end()) {
              t.status = it->second;
            }
          }
          grid.terminals = options.io_layers.empty() ? handoff_pins(tech, grid, profile->io_pin_layers[0], profile->io_pin_layers[1])
                                                     : handoff_pins(tech, grid, options.io_layer_names(tech));
        }
        auto terminals = std::move(grid.terminals);
        for (size_t i = 0; i < frame.terminals.size(); ++i) {
          if (i >= terminals.size() || terminals[i].name != frame.terminals[i].name) {
            throw std::runtime_error("legroute power-grid generation reordered signal IOs");
          }
          terminals[i].status = frame.terminals[i].status;
        }
        // Retain the supply terminals referenced by SPECIALNETS as well as the
        // PG-aware signal IOs. This routing frame is separate from v.fp and its
        // original signal-only placement/RC arrays.
        frame.terminals = std::move(terminals);
        auto supply = std::make_shared<ph::Floorplan>();
        supply->dbu = grid.dbu;
        supply->special_nets = std::move(grid.special_nets);
        supply->vias = std::move(grid.vias);
        supply->nondefault_rules = std::move(grid.nondefault_rules);
        supply->snapshot_ndr = std::move(grid.snapshot_ndr);
        power.generated_grid = std::move(supply);
      } else {
        budget_planned_grid(tech, frame, profile, power);
      }
      return profile && profile->provides(ph::Tech_policy::route) ? profile : ph::detect_tech_profile(tech);
    };
    if (options.legroute) {
      clean_cuts_probe = [&](const dp::Design& physical) {
        try {
          auto frame = sat_frame(physical, false);
          if (options.handoff_taps) {
            add_handoff_taps(frame);
          }
          Legroute_power power;
          const auto* profile = legroute_power(frame, power);
          auto lopt = options.legroute_options;
          lopt.capacity_share = legroute_capacity_share(options);
          lopt.macro_halo_x_dbu = v.halo_x;
          lopt.macro_halo_y_dbu = v.halo_y;
          Legroute_cut_check bound;
          const auto measured = legroute_clean_cut_probe(tech, frame, lopt, power, profile, options.legroute_plan.net_pops, bound);
          if (!measured) {
            return true;  // the cut already proves congestion
          }
          const auto& plan = *measured;
          const bool congested = plan.residual() > 0;
          std::fprintf(stderr, "legroute clean-cut probe: residual %zu (overflow tracks %zu, edges %zu, unrouted %zu): clean cuts %s\n", plan.residual(),
                       plan.overflow_tracks, plan.overflow_edges, plan.unrouted, congested ? "kept" : "skipped");
          return congested;
        } catch (const std::exception& e) {
          std::fprintf(stderr, "legroute clean-cut probe failed (%s): clean cuts kept\n", e.what());
          return true;
        }
      };
    }
    const auto terminal_controls = [&](const ph::Floorplan& frame) {
      auto terminal_config = options.terminal_legalize_options;
      terminal_config.prects = v.prects;
      terminal_config.route_drc = options.satlegalize_route;
      terminal_config.route_vias = options.satlegalize_route_vias ? tech_profile : nullptr;
      terminal_config.target_density = options.density;
      terminal_config.macro_halo_x_dbu = v.halo_x;
      terminal_config.macro_halo_y_dbu = v.halo_y;
      terminal_config.macro_halos = v.macro_halos;
      set_terminal_grid(tech, frame, options, route_grid_bins(control.auxiliary_bins, metrics.bins_x), route_grid_bins(control.auxiliary_bins, metrics.bins_y),
                        terminal_config);
      if (v.partitioned()) {
        restrict_chunk_domains(tech, frame, chunk_regions(v, *v.chunk_homes, frame), terminal_config);
      }
      return terminal_config;
    };
    // The plan and the final handoff must use the same packing policy.
    // Nearest-site anchors can fragment all long runs of free rows. Retry
    // atomically in height order before asking for more area. Bad sites,
    // access patterns, rail parity and work limits are not capacity errors.
    const auto anchor_frame = [&](ph::Floorplan& frame, Multirow_options controls) {
      try {
        return anchor_multirow_cells(tech, frame, controls);
      } catch (const Multirow_no_space&) {
        controls.compact = true;
      }
      try {
        return anchor_multirow_cells(tech, frame, controls);
      } catch (const Multirow_no_space& e) {
        if (!options.allow_increase_area || !options.generated_core) {
          throw;
        }
        const double utilization = options.utilization * options.area_step;
        std::fprintf(stderr, "%s; placement restarts at utilization %.3f\n", e.what(), utilization);
        throw Placement_area_restart(utilization, std::min(options.density, utilization + .05));
      }
    };
    struct Plan_snapshot {
      dp::Design design;
      std::vector<ph::Terminal> signal_pins;
      timing::Feedback timing;
      std::optional<Placement_session::Snapshot> optimizer;
      // the measured frame and the plan's inputs: the real capacity verdict routes the selected round's frame again
      ph::Floorplan frame;
      Legroute_power power;
      const ph::Tech_profile* profile = nullptr;
      Legroute_options lopt;
    };
    std::optional<Plan_snapshot> measured_plan;
    std::optional<Planning_selection> plan_selection;
    const auto install_planned_pose = [&](dp::Design& design, const ph::Floorplan& frame) {
      sat_install(design, frame);
      // capture(false) and ordinary timing snapshots retain the view's CORE
      // orientations. Keep that view in sync with the native pose, including
      // when a later candidate is rejected and the measured incumbent returns.
      for (size_t i = 0; i < v.cells.size(); ++i) {
        v.cells[i].place = frame.components[i].place;
      }
      detail::install_handoff_io(design, v.fp.terminals, v.terminal_begin, frame.terminals);
    };
    const auto write_legroute_input = [&](const ph::Floorplan& frame, const Legroute_power& power, const std::string& directory) {
      if (!options.snapshots) {
        return;
      }
      // Keep the exact geometry and timing used by this routing measurement.
      // The regular GP snapshot precedes the planning updates, and final STA
      // need not retain the same routing priorities after legalization.
      fs::create_directories(directory);
      auto saved = frame;
      saved.special_nets.insert(saved.special_nets.end(), power.power_nets.begin(), power.power_nets.end());
      saved.vias.insert(saved.vias.end(), power.power_vias.begin(), power.power_vias.end());
      if (const auto& supply = power.generated_grid) {
        saved.special_nets.insert(saved.special_nets.end(), supply->special_nets.begin(), supply->special_nets.end());
        saved.vias.insert(saved.vias.end(), supply->vias.begin(), supply->vias.end());
      }
      ph::write_def(saved, directory + "/input.def");
      std::ofstream timing_file(directory + "/timing.tsv");
      timing_file << "# physical_pin slack_ps clock_bit; routing priorities, not sign-off timing\n" << std::setprecision(17);
      std::set<std::string> written;
      for (const auto& net : frame.nets) {
        for (const auto& pin : net.connections) {
          const auto rank = final_gp_timing.pin_rank(pin.instance, pin.pin);
          const auto name = pin.instance == "PIN" ? pin.pin.str() : pin.instance + ":" + pin.pin;
          if ((std::isfinite(rank.slack) || rank.clock) && written.insert(name).second) {
            timing_file << std::quoted(name) << '\t' << (std::isfinite(rank.slack) ? rank.slack * final_gp_timing.time_unit_ps : 0) << '\t' << rank.clock
                        << '\n';
          }
        }
      }
      if (!timing_file) {
        throw std::runtime_error("cannot write legroute input timing");
      }
    };
    // Boundary refinement operates on a separate split-net Design and releases
    // it before returning. Recovery must receive the physical topology itself,
    // not just an estimator with its boundary-pin vector cleared.
    const auto verify_physical_gp_input = [&](const dp::Design& design) {
      if (design.node_x.size() != v.terminal_begin + v.fp.terminals.size() || design.pin2node.size() != v.pins.size()
          || design.flat_net2pin_start.size() != v.nets.size() + 1) {
        throw std::logic_error("legroute recovery GP still contains virtual region nodes or split nets");
      }
      size_t net = 0, pin_index = 0;
      for (const auto& [driver, sinks] : v.nets) {
        (void)driver;
        if (size_t(design.flat_net2pin_start[net]) != pin_index || size_t(design.flat_net2pin_start[net + 1]) != pin_index + 1 + sinks.size()) {
          throw std::logic_error("legroute recovery GP retained split region connectivity");
        }
        pin_index += 1 + sinks.size();
        ++net;
      }
      for (size_t i = 0; i < v.pins.size(); ++i) {
        const auto& pin = v.pins[i];
        const size_t node = pin.instance == "PIN" ? v.terminal_begin + v.terminal.at(pin.pin) : v.cell.at(pin.instance);
        if (size_t(design.pin2node[i]) != node || size_t(design.flat_net2pin[i]) != i) {
          throw std::logic_error("legroute recovery GP retained a virtual region endpoint");
        }
      }
    };
    // The plan rounds: one round routes the converged placement on the tile grid
    // (legroute_plan), and where the route does not fit it widens the cells of the congested nets (x only, by the
    // measured pressure, the most timing-critical cells keep their size) and resumes global placement from the
    // converged pose; the widths come back afterwards. Every round is measured before it can replace the incumbent.
    Legroute_plan_report measured_report;
    bool measured_local_scope = false;
    bool measured_plan_pass = false;
    bool neighbor_trial = false;
    bool plan_recovery_started = false;
    const bool coarse_feedback = options.legroute_plan.route_model == "coarse";
    // plan.inflate=tile: OpenROAD's routability loop (gpl routeBase.cpp): congested tiles inflate their cells,
    // accumulating, round after round until the route fits (see Legroute_plan in place.hpp)
    const bool tile_inflate = options.legroute_plan.inflate == "tile";
    // A conservative tile route can keep inflating cells even when the real tracks already suffice. Learn
    // where to stop on an identical retry. Never reuse a capacity verdict, or stop at a rejected pose.
    const auto& gate_file = options.legroute_plan.history_file;
    const bool learn_gate = tile_inflate && options.legroute_verdict_real && !gate_file.empty();
    const auto previous_fit = learn_gate ? file_utils::read_file(gate_file) : std::nullopt;
    std::string selected_fit;
    bool fit_hit = false;
    const unsigned feedback_rounds = tile_inflate ? options.legroute_plan.tile_rounds : options.legroute_plan.rounds;
    std::vector<double> tile_ratio;  // accumulated area ratio per movable cell
    double tile_added = 0;           // accumulated inflation area
    size_t tile_best = std::numeric_limits<size_t>::max();
    unsigned tile_misses = 0;
    const bool dense = tile_inflate && options.legroute_verdict_real && options.legroute_plan.dense;
    size_t best_cut_excess = std::numeric_limits<size_t>::max();
    unsigned stalled_cuts = 0;
    // plan.accept_hpwl: the best HPWL and residual of the rounds not rejected so far
    double accept_best_hpwl = 0;
    size_t accept_best_residual = 0;
    size_t accept_best_select = 0;  // the same with plan.local_select (per-gcell terms included)
    // What the gate cost (both loops report it).
    size_t gate_first_residual = 0, gate_first_overflow = 0;
    unsigned gate_resumes = 0;
    bool chains_spread = false;  // by a resumed solve since their stages were last put in order
    double gate_gp_seconds = 0;
    // (A8) where the gate's time goes: its global routes, the timing refreshes inside its GP resumes, and the
    // process CPU (all threads) of the gate and of its GP resumes
    double gate_route_seconds = 0, gate_timing_seconds = 0, gate_gp_cpu_seconds = 0;
    const auto process_cpu_s = [] {
      timespec ts{};
      if (::clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0) {
        return 0.0;
      }
      return double(ts.tv_sec) + double(ts.tv_nsec) * 1e-9;
    };
    std::string gate_stop;
    std::string gate_cut_reason;  // non-empty: the cut check bounds the overflow
    Legroute_cut_check gate_cut;  // the last measured round's
    // Where the last measured round overflows (B5): per direction the box of the gcells with an edge over its limit
    // (col_lo, row_lo, col_hi, row_hi; -1: none) and the tracks over; with the cut check, the short-of-tracks report.
    struct Short_where {
      std::array<int, 4> box_h{-1, -1, -1, -1}, box_v{-1, -1, -1, -1};
      size_t excess_h = 0, excess_v = 0;
      bool measured = false;  // a tile map was routed (the tile loop): the demand ratios are known
    };
    Short_where gate_where;
    std::optional<Legroute_options::Buffer_drive> prepared_drive;
    // true: the round needs no further recovery slice (the route fits, the candidate was rejected, the budget is
    // spent, or this is a measure-only round)
    const auto run_plan_round = [&](dp::Design& design, unsigned round, bool measure_only = false,
                                    size_t incumbent_limit = std::numeric_limits<size_t>::max()) {
      measured_plan.reset();
      measured_report = {};
      measured_local_scope = false;
      measured_plan_pass = false;
      const unsigned plan_iterations = std::max(50u, options.legroute_plan.iterations);
      const auto start = std::chrono::steady_clock::now();
      Legroute_power power;
      if (control.checkpoint) {
        // The terminal refresh otherwise happens only after planning. Using an
        // empty or stale ranking here changes routing order and can hide the
        // very congestion the timed global pass will encounter.
        refresh_weights(design);
      }
      const size_t cleared = off_macros(design);
      if (cleared) {
        std::fprintf(stderr, "legroute plan %u: %zu cells moved clear of macros and placement reserves before the route\n", round, cleared);
      }
      auto frame = sat_frame(design, false);
      std::vector<Cell_move> trades;
      if (std::exchange(chains_spread, false)) {
        // The solve keeps the stages of a chain near each other, not in their order.
        for (size_t c = 0; c < std::min(size_t(design.num_movable), frame.components.size()); ++c) {
          const auto& at = frame.components[c].place;
          trades.push_back({c, int64_t(at.x), int64_t(at.y)});
        }
        order_chains(frame, tech, trades);
        // Reject a permutation as a unit. A partial exchange can put two
        // stages at the same site or score a pose that GP cannot retain.
        if (!design.node_boxes.empty() && std::ranges::any_of(trades, [&](const Cell_move& m) {
              const auto& b = design.node_boxes.at(m.component);
              return m.x < b.xl || m.x > b.xh || m.y < b.yl || m.y > b.yh;
            })) {
          trades.clear();
        }
        for (const auto& [c, x, y] : trades) {
          design.node_x[c] = frame.components[c].place.x = x;
          design.node_y[c] = frame.components[c].place.y = y;
        }
        std::fprintf(stderr, "legroute plan %u: %zu stages of buffer chains traded places\n", round, trades.size());
      }
      const auto core_origins = multirow_cells ? first_core_rows(frame) : std::map<std::string, int64_t>{};
      if (options.handoff_taps) {
        add_handoff_taps(frame);
      }
      if (multirow_cells) {
        anchor_frame(frame, anchor_controls(options, terminal_controls(frame), core_origins));
      }
      const auto* profile = legroute_power(frame, power);
      // Power-aware IO legalization can change both track and layer. STA,
      // later GP and rollback must all observe this measured signal pose;
      // appended supply terminals are outside the placement arrays.
      detail::install_handoff_io(design, v.fp.terminals, v.terminal_begin, frame.terminals);
      if (control.checkpoint && (pg_profile || neighbor_trial || cleared || !trades.empty())) {
        refresh_weights(design);
      }
      if (live_session) {
        live_session->synchronize(design, control, session_identities(), "plan_measure");
      }
      auto lopt = options.legroute_options;
      // Try nearby destinations first, a few times: the planned buffers move with the cells and can fill another tile. If that
      // doesn't suffice, let timing-driven GP spread the remaining hot tiles. It costs far more wire and slack than a few moved cells.
      if (tile_inflate && !measure_only && round < options.legroute_repair_passes && !gate_resumes && options.legroute_verdict_real) {
        lopt.repair_moves = options.legroute_repair_moves;
        lopt.repair_reach = options.legroute_repair_reach;
        // Use the same escape from a blocked window as the final capacity check
        // before resuming global placement for a handful of trapped cells.
        lopt.extend_repair = options.channel_refine;
      }
      keep_moves_home(design, lopt);
      // The placement view stores the nets separately. Wait for the first
      // connected frame so the planner can distinguish sampled enables
      // from clock branches, then reuse that topology across pose changes.
      const bool virtual_clock = options.clock_after_gr && !options.has_physical_clock_tree();
      if (!prepared_drive && (options.plan_global_buffers || virtual_clock)) {
        prepared_drive = global_buffer_drive(options, graph, &frame);
      }
      if (options.plan_global_buffers) {
        lopt.buffer_drive = *prepared_drive;
      }
      if (virtual_clock) {
        lopt.virtual_clock_master = prepared_drive->master;
        lopt.virtual_clock_leaf_fanout = options.clock_leaf_fanout;
        lopt.virtual_clock_trunk_fanout = options.clock_trunk_fanout;
      }
      lopt.capacity_share = legroute_capacity_share(options);
      lopt.macro_halo_x_dbu = v.halo_x;
      lopt.macro_halo_y_dbu = v.halo_y;
      lopt.open_margins = margins_open;
      const std::string round_dir = options.output_dir.empty() ? std::string{} : options.output_dir + std::format("/legroute_plan{}", round);
      if (!round_dir.empty()) {
        // An outer area retry replays round 0 into the same workdir: archive every earlier attempt's plan rounds and
        // its timing/selection reports whole (legroute_attempts/<k>/legroute_plan*), so no file mixes two attempts.
        if (round == 0 && std::filesystem::exists(round_dir)) {
          namespace fs = std::filesystem;
          const fs::path base = options.output_dir;
          size_t k = 0;
          while (fs::exists(base / "legroute_attempts" / std::to_string(k))) {
            ++k;
          }
          const fs::path archive = base / "legroute_attempts" / std::to_string(k);
          fs::create_directories(archive);
          for (const auto& entry : fs::directory_iterator(base)) {
            // the round directories plus the attempt's legroute_plan_timing.json / legroute_plan_selection.json
            if (entry.path().filename().string().starts_with("legroute_plan")) {
              fs::rename(entry.path(), archive / entry.path().filename());
            }
          }
        }
        std::filesystem::create_directories(round_dir);
        write_legroute_input(frame, power, round_dir);
      }
      Legroute_congestion tile_map;
      gate_cut = {};
      std::optional<flow_trace::Step> route_step(std::in_place, "global_route");
      // Keep the full options in the snapshot for the independent verdict. A short
      // route measures actual track and pin limits before committing to another GP.
      auto steer = lopt;
      unsigned pops = options.legroute_plan.net_pops;
      if (dense) {
        steer = real_capacity_options(lopt);
        steer.global_rounds = std::min(steer.global_rounds, 2u);
        pops = std::min(pops, options.legroute_plan.route_net_pops);
        // Only a failed pose uses this soft knee. An isolated busy GCell
        // does not veto a route that fits the real five-by-five window.
        if (steer.cell_density_limit > 0) {
          steer.cell_density_limit = std::min(.8, steer.cell_density_limit);
        }
      }
      auto plan = legroute_plan(tech, frame, final_gp_timing, steer, power, profile, pops, tile_inflate ? &tile_map : nullptr, nullptr, nullptr,
                                tile_inflate ? &gate_cut : nullptr);
      if (dense && (plan.unrouted || plan.overflow_tracks) && !gate_cut.minimum_overflow) {
        // The short route leaves nets and tracks over that the full one still resolves. Take the full one before the cells are
        // spread: a resumed GP costs far more time, wire and slack.
        const auto short_route = std::tuple{plan.overflow_tracks, plan.unrouted, plan.seconds};
        auto full = real_capacity_options(lopt);
        full.rescue_pops = options.legroute_rescue_pops;
        tile_map = {};
        gate_cut = {};
        plan = legroute_plan(tech, frame, final_gp_timing, full, power, profile, options.legroute_plan.net_pops, &tile_map, nullptr, nullptr, &gate_cut);
        plan.seconds += std::get<2>(short_route);
        std::fprintf(stderr, "legroute plan %u: at full effort %zu overflow tracks and %zu unresolved nets, not %zu and %zu\n", round, plan.overflow_tracks,
                     plan.unrouted, std::get<0>(short_route), std::get<1>(short_route));
        steer = std::move(full);
        pops = options.legroute_plan.net_pops;
      }
      if (dense && legroute_fit_buffers(tech, frame, final_gp_timing, steer, power, profile, pops, plan, &tile_map, &gate_cut)) {
        std::fprintf(stderr, "legroute plan %u: buffers planned again where there is room, %zu tiles are still short\n", round,
                     plan.pin_full_gcells + plan.density_full_gcells + plan.hard_pin_full_gcells);
      }
      // The placement and the first route respect the margins of the macros. What they leave over may use them, and the later steps follow
      // the plan that did.
      if (dense && options.buffers_after_gr && legroute_open_margins(tech, frame, final_gp_timing, steer, power, profile, pops, plan, &tile_map, &gate_cut)) {
        lopt.open_margins = margins_open = true;
      }
      route_step.reset();
      // Where the route does not fit: the cells of the nets under pressure, and the neighbourhood of the hot tiles.
      const auto& fill = plan.component_pressure;
      std::vector<size_t> affected_components;
      std::vector<char> local_cells(size_t(design.num_movable), 0);
      size_t nearby_cells = 0;
      bool local_scope = false;
      const unsigned local_tiles = std::max(1u, options.legroute_plan.local_tiles);
      if (plan.residual()) {
        for (size_t i = 0; i < local_cells.size(); ++i) {
          local_cells[i] = plan.component_hot_distance[i] <= local_tiles;
          nearby_cells += local_cells[i];
        }
        // A small absolute patch may still cover most of a small design.
        // Treat it as localized only when a quarter of the movable cells
        // bounds the affected neighborhood.
        local_scope = !tile_inflate && nearby_cells > 0 && nearby_cells <= size_t(design.num_movable) / 4;
        std::fprintf(stderr, "legroute plan %u: %zu hot tiles, %zu nearby cells, %s feedback\n", round, plan.hot_tiles, nearby_cells,
                     local_scope ? "local" : "whole-placement");
      }
      measured_local_scope = local_scope;
      for (size_t i = 0; i < fill.size(); ++i) {
        if (fill[i] > 1) {
          affected_components.push_back(i);
        }
      }
      const size_t local_excess = plan.pin_full_gcells + plan.density_full_gcells + plan.hard_pin_full_gcells;
      plan_residual = dense ? plan.unrouted + plan.overflow_tracks + local_excess : plan.residual();
      // local_soft + local_rounds (I-a): the route fits but gcells are over a local limit: up to local_rounds more
      // rounds spread them (bounded; with plan.accept_hpwl a round that inflates the boxes is rejected and stops them)
      // A comfort target can expire. An actual shortage, including the
      // pins and sites reserved by virtual stages, still needs feedback.
      const bool full = options.legroute_verdict_real && (plan.pin_full_gcells || plan.density_full_gcells || plan.hard_pin_full_gcells);
      const bool local_more
          = tile_inflate && plan_residual == 0
            && (full || (options.legroute_options.local_soft && plan.placed_local_residual() > 0 && round < options.legroute_plan.local_rounds));
      // plan.local_select (with local_soft): the rounds are still ranked (selection, plan.accept_hpwl, patience) by the
      // full residual, the per-gcell terms included; local_soft then only decides when the loop may stop. Without it a
      // compact round with gcells over the local limits wins
      const bool local_select = !dense && options.legroute_options.local_soft && options.legroute_plan.local_select;
      const size_t select_residual = local_select ? plan.routing_residual() + plan.local_residual() : plan_residual;
      std::fprintf(stderr,
                   "legroute plan %u: %zu signals (%zu timed), %zu unresolved, %zu maze attempts reached the search limit, %zu "
                   "topology-disconnected nets, "
                   "%zu overflow edges / %zu tracks (H %zu, V %zu), %zu pops, %.3f s\n",
                   round, plan.signals, plan.timed_signals, plan.unrouted, plan.search_limited, plan.topology_disconnected, plan.overflow_edges,
                   plan.overflow_tracks, plan.overflow_tracks_h, plan.overflow_tracks_v, plan.search_pops, plan.seconds);
      gate_route_seconds += plan.seconds;
      // Of the nets that cross a gcell edge, the ones whose tree no straight, L or Z route could make. They end unrouted 9 to
      // 26 times as often as the rest, and a placement that routes has few.
      std::fprintf(stderr, "legroute plan %u: %zu of %zu crossing nets needed the maze, in %zu gcells\n", round, plan.maze_nets, plan.crossing_nets,
                   plan.maze_gcells);
      // The cut check (2.2), on the tile map of this route: a report (the gate log, the ledger).
      gate_cut_reason = {};
      std::string gate_cut_json = "null";
      if (tile_inflate && tile_map.cols > 0 && tile_map.rows > 0) {
        gate_where = {};
        gate_where.measured = true;
        for (int x = 0; x < tile_map.cols; ++x) {
          for (int y = 0; y < tile_map.rows; ++y) {
            const size_t t = size_t(x) * size_t(tile_map.rows) + size_t(y);
            for (int dir = 0; dir < 2; ++dir) {
              const auto& demand = dir == 0 ? tile_map.demand_h : tile_map.demand_v;
              const auto& limit = dir == 0 ? tile_map.limit_h : tile_map.limit_v;
              if (t >= demand.size() || t >= limit.size() || int64_t(demand[t]) <= int64_t(limit[t])) {
                continue;
              }
              auto& box = dir == 0 ? gate_where.box_h : gate_where.box_v;
              if (box[0] < 0) {
                box = {x, y, x, y};
              } else {
                box = {std::min(box[0], x), std::min(box[1], y), std::max(box[2], x), std::max(box[3], y)};
              }
              (dir == 0 ? gate_where.excess_h : gate_where.excess_v) += size_t(int64_t(demand[t]) - std::max<int64_t>(0, limit[t]));
            }
          }
        }
        if (plan_residual && gate_cut.cut_ratio >= 1) {
          gate_cut_reason
              = std::format("cut-bound: {} nets cross the {} boundary at {} {} over {} tracks", gate_cut.cut_nets, gate_cut.cut_vertical ? "column" : "row",
                            gate_cut.cut_vertical ? "column" : "row", gate_cut.cut_index, gate_cut.cut_tracks);
        } else if (plan_residual && std::max(gate_cut.span_ratio_h, gate_cut.span_ratio_v) >= 1) {
          gate_cut_reason = std::format("global: the net spans need {:.3f} H / {:.3f} V of the grid's tracks", gate_cut.span_ratio_h, gate_cut.span_ratio_v);
        }
        std::fprintf(stderr,
                     "legroute gate %u: cut check: worst %s boundary %d, %zu nets over %zu tracks (%.3f); net spans over "
                     "capacity H %.3f V %.3f; routed demand H %.3f V %.3f; %.1f%% of the gcells at or over 1%s%s\n",
                     round, gate_cut.cut_vertical ? "column" : "row", gate_cut.cut_index, gate_cut.cut_nets, gate_cut.cut_tracks, gate_cut.cut_ratio,
                     gate_cut.span_ratio_h, gate_cut.span_ratio_v, gate_cut.demand_ratio_h, gate_cut.demand_ratio_v, 100 * gate_cut.hot_share,
                     gate_cut_reason.empty() ? "" : "; ", gate_cut_reason.c_str());
        gate_cut_json = std::format(
            R"({{"cut_ratio":{},"cut_vertical":{},"cut_index":{},"cut_nets":{},"cut_tracks":{},"span_ratio_h":{},"span_ratio_v":{},"demand_ratio_h":{},"demand_ratio_v":{},"hot_share":{},"bound":"{}"}})",
            gate_cut.cut_ratio, gate_cut.cut_vertical, gate_cut.cut_index, gate_cut.cut_nets, gate_cut.cut_tracks, gate_cut.span_ratio_h, gate_cut.span_ratio_v,
            gate_cut.demand_ratio_h, gate_cut.demand_ratio_v, gate_cut.hot_share, gate_cut_reason);
      }
      if (!round_dir.empty()) {
        write_legroute_plan_failures(plan, round_dir + "/plan_failures.tsv");
        std::ofstream report(round_dir + "/plan.json");
        // the round's own fields, then the route's (legroute_plan_json) in the same object
        report << std::format(
            R"({{"backend":"native","global_astar_weight":{},"global_pattern":{},"capacity_share":{},"measure_only":{},"nearby_cells":{},"local_scope":{},"gate_cut":{},)",
            options.legroute_options.global_astar_weight, options.legroute_options.global_pattern,
            dense ? legroute_real_share(lopt, profile) : legroute_capacity_share(options), measure_only, nearby_cells, local_scope, gate_cut_json)
               << legroute_plan_json(plan).substr(1) << '\n';
        if (!report) {
          throw std::runtime_error("cannot write legroute plan report");
        }
      }
      measured_plan.emplace(Plan_snapshot{design, v.fp.terminals, final_gp_timing, live_session ? std::optional{live_session->snapshot()} : std::nullopt, frame,
                                          power, profile, lopt});
      measured_report = plan;
      {
        const auto report_selection = [&] {
          if (!options.output_dir.empty()) {
            std::ofstream report(options.output_dir + "/legroute_plan_timing.json");
            plan_selection->write(report);
            if (!report) {
              throw std::runtime_error("cannot write legroute planning timing decisions");
            }
          }
        };
        bool accepted = false;
        bool hpwl_reject = false;
        if (tile_inflate && options.legroute_plan.accept_hpwl > 0 && !(dense && !select_residual)) {
          // HPWL in the acceptance (I-a): a round that inflates the boxes more than it clears the residual is rejected
          const double round_hpwl = dp::hpwl(design);
          double rise = 0, fall = 0;
          if (round > 0 && accept_best_hpwl > 0 && round_hpwl > options.legroute_plan.accept_hpwl * accept_best_hpwl
              && (!options.legroute_plan.accept_hpwl_fits || accept_best_residual == 0)) {
            rise = round_hpwl / accept_best_hpwl - 1;
            fall = accept_best_select > 0 ? 1 - double(select_residual) / double(accept_best_select) : 0;
            hpwl_reject = fall < rise;
          }
          if (!hpwl_reject && local_select) {
            // plan.local_select: a round is judged against the last round the test kept, HPWL and residual of the same
            // pose (the round-0 re-GP shrinks the HPWL but raises the per-gcell terms: the minima of different rounds
            // would reject every later round that spreads it)
            accept_best_hpwl = round_hpwl;
            accept_best_residual = round == 0 ? plan_residual : std::min(accept_best_residual, plan_residual);
            accept_best_select = select_residual;
          } else if (!hpwl_reject) {
            accept_best_hpwl = round == 0 ? round_hpwl : std::min(accept_best_hpwl, round_hpwl);
            accept_best_residual = round == 0 ? plan_residual : std::min(accept_best_residual, plan_residual);
            accept_best_select = round == 0 ? select_residual : std::min(accept_best_select, select_residual);
          }
          std::fprintf(stderr, "legroute plan %u: HPWL %.6g (best %.6g, +%.1f%%), residual %zu (best %zu, -%.1f%%)%s%s\n", round, round_hpwl, accept_best_hpwl,
                       accept_best_hpwl > 0 ? 100 * (round_hpwl / accept_best_hpwl - 1) : 0.0, select_residual, accept_best_select, 100 * fall,
                       select_residual != plan_residual ? " (plan.local_select: per-gcell terms included)" : "",
                       hpwl_reject ? ": rejected by plan.accept_hpwl" : "");
        }
        try {
          // Prefer a measured pose that clears all capacity checks to a smaller comfort residual on a failing pose.
          // The retained pose still receives the independent real-capacity route.
          const bool capacity_fit = !hpwl_reject && options.legroute_verdict_real && !legroute_failure(plan, false, "comfort").failed;
          accepted = plan_selection->consider(round, hpwl_reject ? std::numeric_limits<size_t>::max() : select_residual, measured_plan->timing, capacity_fit);
        } catch (...) {
          report_selection();
          throw;
        }
        report_selection();
        const auto& decision = plan_selection->last();
        std::fprintf(stderr, "legroute plan %u: candidate %s (%s), estimated worst data-pin slack %s ps\n", round, accepted ? "accepted" : "rejected",
                     decision.reason.c_str(), decision.worst_data_slack_ps ? std::format("{:.3f}", *decision.worst_data_slack_ps).c_str() : "unavailable");
        if (learn_gate && accepted) {
          auto key = hash_text(std::format("tile-v1:{}:{}:{}:{}:{}:{}", env, round, tile_map.cols, tile_map.rows, plan.unrouted, plan.overflow_tracks));
          const auto bind = [&](const auto& values) {
            key = hash_text(std::to_string(values.size()), key);
            if (!values.empty()) {
              key = hash_text(std::string_view(reinterpret_cast<const char*>(values.data()), values.size() * sizeof(values.front())), key);
            }
          };
          bind(design.node_x);
          bind(design.node_y);
          bind(design.node_size_x);
          bind(design.node_size_y);
          bind(design.pin2node);
          bind(design.flat_net2pin);
          bind(design.flat_net2pin_start);
          bind(design.net_weights);
          bind(tile_map.demand_h);
          bind(tile_map.demand_v);
          bind(tile_map.limit_h);
          bind(tile_map.limit_v);
          bind(tile_map.hard_pin_use);
          selected_fit = std::format("{:016x}\n", key);
          fit_hit = previous_fit == selected_fit;
        }
        measured_plan_pass = plan_residual == 0 && !full;
        if (round == 0) {
          gate_first_residual = plan_residual;
          gate_first_overflow = plan.overflow_tracks;
        }
        if (dense && accepted && !select_residual) {
          gate_stop = "real capacity fits";
          return true;
        }
        if (dense && gate_cut.minimum_overflow) {
          // The cut is a lower bound for this pose, not for other placements.
          // Allow movement to improve it, but stop spending GP on a plateau.
          if (gate_cut.minimum_overflow < best_cut_excess) {
            best_cut_excess = gate_cut.minimum_overflow;
            stalled_cuts = 0;
          } else if (++stalled_cuts >= 2) {
            gate_stop = "no reduction in unavoidable cut overflow";
            return true;
          }
        } else {
          best_cut_excess = std::numeric_limits<size_t>::max();
          stalled_cuts = 0;
        }
        if (fit_hit) {
          gate_stop = "matched previous real-capacity fit";
          return true;
        }
        if (tile_inflate) {
          // OpenROAD keeps inflating through rounds that are worse than the best one, and stops after tile_patience
          // rounds without a 0.5% gain; the best measured round is installed at the end either way.
          if (double(select_residual) < double(tile_best) * .995) {
            tile_best = select_residual;
            tile_misses = 0;
          } else {
            ++tile_misses;
          }
          if (hpwl_reject) {
            gate_stop = "hpwl: the round raised the HPWL more than it cleared the residual";
            std::fprintf(stderr, "legroute plan %u: tile loop stops (%s)\n", round, gate_stop.c_str());
            return true;
          }
          const auto& nearby = plan.repairs.empty() ? plan.pin_moves : plan.repairs;
          if (!measure_only && round < feedback_rounds && !nearby.empty()) {
            size_t moved = 0;
            for (const auto& move : nearby) {
              if (move.component >= size_t(design.num_movable)) {
                continue;
              }
              if (!design.node_boxes.empty()) {
                const auto& box = design.node_boxes.at(move.component);
                if (move.x < box.xl || move.x > box.xh || move.y < box.yl || move.y > box.yh) {
                  continue;
                }
              }
              design.node_x[move.component] = move.x;
              design.node_y[move.component] = move.y;
              ++moved;
            }
            if (moved) {
              neighbor_trial = true;
              diag::outcome("synth.gr", "gr-neighbor-spread", "time").msg("Moved {} cells from overfull gcells after round {}", moved, round).emit();
              return false;
            }
          }
          if ((measured_plan_pass && !local_more) || round >= feedback_rounds || tile_misses >= options.legroute_plan.tile_patience) {
            gate_stop = measured_plan_pass ? "the route fits" : round >= feedback_rounds ? "round limit" : "no progress";
            std::fprintf(stderr, "legroute plan %u: tile loop stops (%s)\n", round, gate_stop.c_str());
            return true;
          }
        } else if (!plan_selection->recovery_stop_reason(feedback_rounds, measured_plan_pass).empty()) {
          return true;  // restore the measured incumbent without another GP slice
        }
      }
      // Do not spend another GP slice on a candidate already worse than the incumbent.
      if (measure_only || (!plan_residual && !local_more) || (!tile_inflate && plan_residual > incumbent_limit)) {
        return true;
      }
      const bool local_bounds = local_scope && options.legroute_plan.local_tiles > 0;
      const auto weight = node_weight_criticality(design);  // max net weight, at least 1
      double guard = INFINITY;
      if (design.num_movable > 0) {
        std::vector<double> w(weight.begin(), weight.begin() + design.num_movable);
        std::ranges::nth_element(w, w.begin() + w.size() * 9 / 10);
        guard = w[w.size() * 9 / 10];
        if (guard <= 1) {  // untimed weights: nobody is protected
          guard = INFINITY;
        }
      }
      std::vector<double> grow(design.num_movable, 0);  // added width per movable cell
      double movable_area = 0, added = 0;
      for (int i = 0; i < design.num_movable; ++i) {
        movable_area += design.node_size_x[i] * design.node_size_y[i];
      }
      if (tile_inflate) {
        // the cells whose centre is in a congested tile grow by min((c / min)^e, max), the round's share of the
        // budget scaling every tile's growth down when it is exceeded (OpenROAD scaleInflationToBudget)
        const auto& lp = options.legroute_plan;
        if (tile_ratio.empty()) {
          tile_ratio.assign(size_t(design.num_movable), 1.0);
        }
        std::vector<double> step(size_t(design.num_movable), 1.0);
        double step_area = 0;
        const double tw = double(tile_map.bounds.xh - tile_map.bounds.xl) / std::max(1, tile_map.cols);
        const double th = double(tile_map.bounds.yh - tile_map.bounds.yl) / std::max(1, tile_map.rows);
        size_t hot = 0, tile_guarded = 0, tile_capped = 0;
        for (int i = 0; i < design.num_movable && tile_map.cols > 0 && tile_map.rows > 0; ++i) {
          if (!design.node_macro.empty() && design.node_macro[size_t(i)]) {
            continue;
          }
          const double cx = design.node_x[i] + design.node_size_x[i] / 2, cy = design.node_y[i] + design.node_size_y[i] / 2;
          const int tx = std::clamp(int((cx - tile_map.bounds.xl) / tw), 0, tile_map.cols - 1);
          const int ty = std::clamp(int((cy - tile_map.bounds.yl) / th), 0, tile_map.rows - 1);
          const size_t t = size_t(tx) * size_t(tile_map.rows) + size_t(ty);
          // the worse of the tile's H use, V use and hard pins against their limit: a tile over its hard-pin limit
          // spreads like a tile over its tracks
          const double c = std::max({t < tile_map.horizontal.size() ? tile_map.horizontal[t] : 0.0, t < tile_map.vertical.size() ? tile_map.vertical[t] : 0.0,
                                     t < tile_map.hard_pin_use.size() ? tile_map.hard_pin_use[t] : 0.0});
          // A difficult color starts spreading earlier on the present
          // tile map. The timing guard and total area cap still apply.
          const double pressure = options.calibration && size_t(i) < v.cells.size() ? options.calibration->spread(v.cells[i].name.str()) : 0;
          const double threshold = lp.tile_min_congestion * (1 - .10 * pressure);
          if (c < threshold) {
            continue;
          }
          // the most timing-critical cells (top 10% by timing weight) keep their size, as in the pressure mode: preserve the
          // timing-critical paths
          if (weight[size_t(i)] >= guard) {
            ++tile_guarded;
            continue;
          }
          double r = std::min(std::pow(c / threshold, lp.tile_exponent), lp.tile_max_ratio);
          if (lp.tile_cell_max > 0 && r > lp.tile_cell_max / tile_ratio[size_t(i)]) {  // the accumulated ratio stays within tile_cell_max
            r = lp.tile_cell_max / tile_ratio[size_t(i)];
            ++tile_capped;
            if (r <= 1 + 1e-9) {
              continue;
            }
          }
          step[size_t(i)] = r;
          step_area += (r - 1) * tile_ratio[size_t(i)] * design.node_size_x[i] * design.node_size_y[i];
          ++hot;
        }
        const double budget = lp.tile_budget * movable_area;
        const double share = std::min(budget / std::max(1u, lp.tile_budget_parts), std::max(0.0, budget - tile_added));
        const double scale = step_area > share ? (step_area > 0 ? share / step_area : 0) : 1;
        for (int i = 0; i < design.num_movable; ++i) {
          tile_ratio[size_t(i)] *= 1 + (step[size_t(i)] - 1) * scale;
          grow[size_t(i)] = design.node_size_x[i] * (tile_ratio[size_t(i)] - 1);
          added += grow[size_t(i)] * design.node_size_y[i];
        }
        tile_added += step_area * scale;
        // the largest accumulated ratio after this round: with tile_cell_max, the cap binds only when it is reached
        // (tile_capped counts the cells it held this round; 0 in every round = the cap was a no-op)
        const double tile_ratio_max = tile_ratio.empty() ? 1.0 : *std::ranges::max_element(tile_ratio);
        std::fprintf(stderr,
                     "legroute plan %u: tile inflation: %zu cells in congested tiles (%zu timing-critical kept), step area %.4g "
                     "(scale %.3f), total %.4g of budget %.4g; largest accumulated cell ratio %.3f, %zu held by tile_cell_max %g\n",
                     round, hot, tile_guarded, step_area * scale, scale, tile_added, budget, tile_ratio_max, tile_capped, lp.tile_cell_max);
        if (hot == 0 || share <= 0) {
          gate_stop = hot == 0 ? (tile_capped ? "every congested cell at tile_cell_max" : "no congested tile") : "budget spent";
          std::fprintf(stderr, "legroute plan %u: tile loop stops (%s)\n", round, gate_stop.c_str());
          return true;
        }
      }
      for (const size_t i : affected_components) {
        if (tile_inflate || i >= size_t(design.num_movable)) {
          continue;
        }
        // actual route maps replace whole-tree width inflation; a distant endpoint of a congested net does not
        // widen the repair neighborhood
        if (coarse_feedback || (local_scope && !local_cells[i])) {
          continue;
        }
        // the most timing-critical cells (top 10% by timing weight, GOALPlace's 10-quantile guard) keep their size
        if (weight[i] >= guard) {
          continue;
        }
        const double ratio = std::clamp(fill[i], 1.0, options.legroute_plan.max_inflate);
        grow[i] = design.node_size_x[i] * (ratio - 1);
        added += grow[i] * design.node_size_y[i];
      }
      // the widened cells must fit the core: the GP target density rises up to 0.90 of the free core area (fixed
      // nodes clipped to the core), beyond that the inflation scales down
      const auto& l = design.layout;
      double fixed_area = 0;
      for (size_t i = design.num_movable; i < design.node_x.size(); ++i) {
        const double w = std::min(design.node_x[i] + design.node_size_x[i], l.xh) - std::max(design.node_x[i], l.xl);
        const double h = std::min(design.node_y[i] + design.node_size_y[i], l.yh) - std::max(design.node_y[i], l.yl);
        fixed_area += std::max(0.0, w) * std::max(0.0, h);
      }
      const double free_area = std::max(0.0, (l.xh - l.xl) * (l.yh - l.yl) - fixed_area);
      const double wanted = added;
      // A repair tries only the inflation that fits, then remeasures. An
      // oversized virtual proposal alone is not a physical capacity proof.
      if (movable_area + added > .90 * free_area) {
        const double scale = added > 0 ? std::max(0.0, .90 * free_area - movable_area) / added : 0;
        for (auto& g : grow) {
          g *= scale;
        }
        added *= scale;
      }
      {
        // Hard feasibility: a widened cell stays within half the core width. GP rejects a movable
        // node wider than the core ('movable node does not fit core'), which the synth driver read as a core too dense
        // and answered with an area retry of the whole flow (NVDLA p: a cell widened x410, 1.10 of the core width).
        const double half_core = .5 * (l.xh - l.xl);
        size_t held = 0;
        for (int i = 0; i < design.num_movable; ++i) {
          if (grow[size_t(i)] > 0 && design.node_size_x[i] + grow[size_t(i)] > half_core) {
            const double kept = std::max(0.0, half_core - design.node_size_x[i]);
            added -= (grow[size_t(i)] - kept) * design.node_size_y[i];
            grow[size_t(i)] = kept;
            ++held;
          }
        }
        if (held) {
          std::fprintf(stderr, "legroute plan %u: %zu widened cells held at half the core width (%.4g)\n", round, held, half_core);
        }
      }
      const double density = free_area > 0 ? std::max(control.target_density, (movable_area + added) / free_area) : control.target_density;
      std::fprintf(stderr,
                   "legroute plan %u: movable area %.4g, free core %.4g (fill %.3f), inflation wanted %.4g kept %.4g, GP target "
                   "density %.3f -> %.3f\n",
                   round, movable_area, free_area, free_area > 0 ? movable_area / free_area : 0.0, wanted, added, control.target_density, density);
      bool inflating = std::ranges::any_of(grow, [](double g) { return g > 0; });
      if (!coarse_feedback && !inflating) {
        // Nothing to widen: the residual is unresolved nets (a search budget, no measured overflow) or overflow
        // whose cells are all timing-protected. A GP slice without inflation has no routing objective, only
        // reshuffles the converged placement (measured: more residual, never less) and costs a full GP budget.
        std::fprintf(stderr, "legroute plan %u: no cell to widen, keeping the measured placement\n", round);
        return true;
      }
      const double hpwl_before = dp::hpwl(design);
      const auto before_x = local_scope ? design.node_x : std::vector<double>{};
      const auto before_y = local_scope ? design.node_y : std::vector<double>{};
      const auto saved_boxes = local_bounds ? design.node_boxes : std::vector<dp::PositionBox>{};
      size_t inflated = 0;
      size_t local_moved = 0;
      unsigned timing_checkpoints = 0;
      double timing_seconds = 0;  // (A8) the timing refreshes of this round's GP resume
      if (local_bounds) {
        if (design.node_boxes.empty()) {
          design.node_boxes.assign(design.node_x.size(), {l.xl, l.yl, l.xh, l.yh});
        }
        for (int i = 0; i < design.num_movable; ++i) {
          const double dx = local_cells[size_t(i)] ? double(plan.tile_width_dbu) * local_tiles : 0;
          const double dy = local_cells[size_t(i)] ? double(plan.tile_height_dbu) * local_tiles : 0;
          auto& box = design.node_boxes[size_t(i)];
          box = {std::max(box.xl, design.node_x[i] - dx), std::max(box.yl, design.node_y[i] - dy), std::min(box.xh, design.node_x[i] + dx),
                 std::min(box.yh, design.node_y[i] + dy)};
        }
      }
      verify_physical_gp_input(design);
      // Known local bounds above are temporary; saved_boxes is restored
      // after the slice. Physical/user node constraints are never cleared.
      // widen around the centre (pins keep their absolute positions), GP from the converged placement, narrow back
      const auto widen = [&](double sign) {
        for (int i = 0; i < design.num_movable; ++i) {
          if (grow[i] <= 0) {
            continue;
          }
          const double half = sign * grow[i] / 2;
          design.node_size_x[i] += 2 * half;
          design.node_x[i] -= half;
          for (int k = design.flat_node2pin_start[i]; k < design.flat_node2pin_start[i + 1]; ++k) {
            design.pin_offset_x[design.flat_node2pin[k]] += half;
          }
          if (!design.node_boxes.empty()) {  // origin bounds shift with the center-preserving width change
            design.node_boxes[i].xl -= half;
            design.node_boxes[i].xh -= half;
          }
        }
      };
      for (double g : grow) {
        inflated += g > 0;
      }
      const unsigned timing_interval
          = control.checkpoint ? std::max(1u, options.legroute_plan.timing_interval ? options.legroute_plan.timing_interval : 5u) : 0;
      const unsigned minimum_steps = std::max(50u, options.legroute_plan.min_iterations);
      // the real cell sizes and pin offsets, captured before widen(1): STA, coarse routing and coarse feature
      // exports all see the physical pose (the optimization's origin moved left by grow / 2)
      auto physical_template = timing_interval || coarse_feedback ? std::optional{design} : std::nullopt;
      const auto to_physical = [&](const dp::Design& snapshot) -> const dp::Design& {
        auto& actual = *physical_template;
        actual.node_x = snapshot.node_x;
        actual.node_y = snapshot.node_y;
        actual.net_weights = snapshot.net_weights;
        for (int i = 0; i < actual.num_movable; ++i) {
          actual.node_x[size_t(i)] += grow[size_t(i)] / 2;
        }
        return actual;
      };
      widen(1);
      planning_clock_layout.reset();
      {  // (A8) the widest widened cell against its own width and the core: the cell repulsion's grid follows it
        double widest = 0, widest_ratio = 1;
        for (int i = 0; i < design.num_movable; ++i) {
          if (grow[size_t(i)] > 0) {
            widest = std::max(widest, design.node_size_x[i]);
            widest_ratio = std::max(widest_ratio, design.node_size_x[i] / std::max(design.node_size_x[i] - grow[size_t(i)], 1e-9));
          }
        }
        std::fprintf(stderr, "legroute plan %u: widest widened cell %.4g (x%.1f of its width, %.3f of the core width)\n", round, widest, widest_ratio,
                     widest / std::max(design.layout.xh - design.layout.xl, 1e-9));
      }
      auto ctl = control;
      if (const double dw = metrics.density_weight > 0 ? metrics.density_weight
                            : gp_density_weight > 0    ? gp_density_weight
                                                       : control.density_weight_seed.value_or(0);
          dw > 0) {
        ctl.density_weight_seed = dw;
      }
      const bool global_recovery = !local_scope;
      // A tile round resumes the converged pose too (plan.inflate=tile is never local_scope): it keeps the final
      // wirelength smoothing and the density weight of the retained session. Restarting them let a short round re-spread
      // the whole placement for a few inflated tiles (s38417 2026-12-11: +90% HPWL, 2.5x route search, 7x memory;
      // frequency unchanged). The first round starts with the weight of the one-step solve that opened the session.
      const bool keep_state = !global_recovery || tile_inflate;
      ctl.target_density = density;
      ctl.fillers_in_whitespace = true;
      ctl.hold_overflow = !global_recovery;
      ctl.post_density_factor = 0;
      if (keep_state) {
        ctl.wirelength_gamma_start = ctl.wirelength_gamma_end;
        ctl.max_step = std::min(ctl.max_step, .05);
      } else {
        ctl.density_weight_seed.reset();
      }
      ctl.legalize = ctl.detailed_place = ctl.macro_only_legalize = false;
      ctl.before_legalize = {};
      ctl.after_macro_legalize = {};
      ctl.progress_observer = {};
      ctl.observer = {};
      ctl.checkpoint = {};
      ctl.checkpoint_interval = 0;
      ctl.checkpoint_final = false;
      ctl.checkpoint_after_density = false;
      ctl.terminal_update = {};
      ctl.terminal_interval = 0;
      ctl.macro_pull_update = {};
      ctl.macro_pull_interval = 0;
      ctl.max_iterations = ctl.schedule_iterations = int(plan_iterations);
      if (minimum_steps > plan_iterations) {
        throw std::invalid_argument("legroute.plan.min_iterations exceeds the planning iteration budget");
      }
      ctl.min_iterations = int(minimum_steps);
      if (timing_interval) {
        if (!control.checkpoint) {
          throw std::invalid_argument("legroute.plan.timing_interval requires a timing checkpoint provider");
        }
        ctl.checkpoint_interval = int(timing_interval);
        ctl.checkpoint_start = 0;
        ctl.checkpoint_final = true;
        ctl.checkpoint_overflow_milestones.clear();
        ctl.checkpoint = [&](const dp::Design& snapshot, int iteration) {
          // Inflation is optimization geometry. STA sees the real cell sizes
          // and pin offsets at the corresponding physical lower-left origins.
          const auto timing_start = std::chrono::steady_clock::now();
          const auto& actual = to_physical(snapshot);
          macro_checkpoint_forced = true;
          planning_refresh = true;
          const auto reset = std::unique_ptr<bool, void (*)(bool*)>(&planning_refresh, [](bool* flag) { *flag = false; });
          auto update = control.checkpoint(actual, iteration);
          timing_seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - timing_start).count();
          if (update.replacement || !update.node_size_x.empty() || !update.node_size_y.empty() || !update.pin_offset_x.empty()
              || !update.pin_offset_y.empty()) {
            throw std::runtime_error("planning timing feedback cannot resize or replace the inflated optimization topology");
          }
          ++timing_checkpoints;
          std::fprintf(stderr, "legroute plan feedback %u: physical timing refreshed at GP step %d\n", round, iteration);
          return update;
        };
      }
      if (coarse_feedback) {
        ctl.routability = ctl.improved_routability = true;
        ctl.route.model = dp::RouteModel::external;
        ctl.route.probe = false;
        ctl.route_external_interval = int(options.legroute_plan.route_interval);
        ctl.route_external = [&](const dp::Design& optimized, int bins_x, int bins_y) {
          const auto& snapshot = to_physical(optimized);
          // Keep the measured PG, row cuts, fixed cells and IO geometry. Only
          // movable physical component poses change; no virtual widths or
          // newly legalized IOs enter this in-flight routing observation.
          auto current = sat_frame(snapshot, false);
          auto routed_frame = frame;
          if (current.components.size() > routed_frame.components.size()) {
            throw std::logic_error("coarse GP snapshot changed the measured component topology");
          }
          for (size_t i = 0; i < current.components.size(); ++i) {
            if (current.components[i].name != routed_frame.components[i].name || current.components[i].macro != routed_frame.components[i].macro) {
              throw std::logic_error("coarse GP snapshot changed a measured component identity");
            }
            routed_frame.components[i].place = current.components[i].place;
          }
          Legroute_congestion tiles;
          auto measured = legroute_plan(tech, routed_frame, final_gp_timing, lopt, power, profile, options.legroute_plan.route_net_pops, &tiles);
          const size_t initial_search_limited = measured.search_limited;
          double sample_seconds = measured.seconds;
          unsigned sample_net_pops = options.legroute_plan.route_net_pops;
          // A few budget-limited connections on an otherwise clear map are
          // not evidence for spreading a previously routable placement.
          // Resolve that ambiguity before their estimated demand inflates it.
          if (measured.search_limited && measured.unrouted == measured.search_limited && !measured.topology_disconnected && !measured.overflow_tracks
              && measured.unrouted <= std::max(size_t(1), measured.signals / 100) && sample_net_pops < options.legroute_plan.net_pops) {
            sample_net_pops = options.legroute_plan.net_pops;
            measured = legroute_plan(tech, routed_frame, final_gp_timing, lopt, power, profile, sample_net_pops, &tiles);
            sample_seconds += measured.seconds;
          }
          const auto& layout = snapshot.layout;
          const auto maps = resample_legroute_congestion(tiles, {layout.xl, layout.yl, layout.xh, layout.yh}, bins_x, bins_y);
          dp::RudyResult route_result;
          route_result.horizontal = maps.horizontal;
          route_result.vertical = maps.vertical;
          route_result.pin_utilization = maps.pin_utilization;
          route_result.measured_nets = int(maps.signals);
          route_result.unroutable_nets = int(maps.unrouted);
          for (size_t k = 0; k < route_result.horizontal.size(); ++k) {
            route_result.horizontal[k] += maps.unresolved_horizontal[k];
            route_result.vertical[k] += maps.unresolved_vertical[k];
          }
          dp::detail::accumulate_overflow(route_result);
          route_result.overflow += double(maps.unrouted) / std::max(size_t(1), maps.signals);
          std::fprintf(stderr, "legroute plan feedback %u: coarse sample %zu signals, %zu unresolved, %zu excess tracks, %.3fs\n", round, measured.signals,
                       measured.unrouted, measured.overflow_tracks, sample_seconds);
          if (!round_dir.empty()) {
            std::ofstream log(round_dir + "/coarse_gp.jsonl", std::ios::app);
            log << std::format(
                R"({{"signals":{},"unrouted":{},"search_limited":{},"overflow_tracks":{},"bins_x":{},"bins_y":{},"overflow":{},"max_utilization":{},"tile_mean_h":{},"tile_mean_v":{},"seconds":{},"net_pops":{},"initial_search_limited":{}}})",
                measured.signals, measured.unrouted, measured.search_limited, measured.overflow_tracks, bins_x, bins_y, route_result.overflow,
                route_result.max_utilization, std::accumulate(maps.mean_horizontal.begin(), maps.mean_horizontal.end(), 0.) / maps.mean_horizontal.size(),
                std::accumulate(maps.mean_vertical.begin(), maps.mean_vertical.end(), 0.) / maps.mean_vertical.size(), sample_seconds, sample_net_pops,
                initial_search_limited)
                << '\n';
            if (!log) {
              throw std::runtime_error("cannot write coarse GP observations");
            }
          }
          return route_result;
        };
      }
      dp::GpState state;
      const auto gp_start = std::chrono::steady_clock::now();
      const auto gp_cpu0 = process_cpu_s();
      const auto placed = live_session ? live_session->advance(design, ctl, session_identities(), "plan_rebalance", minimum_steps, {}, false,
                                                               (!keep_state || coarse_feedback) && !plan_recovery_started, false)
                                       : dreamplace(design, ctl, ctl.checkpoint ? nullptr : &state);
      const unsigned iterations = unsigned(placed.iterations);
      const double round_gp_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - gp_start).count();
      const double round_gp_cpu = process_cpu_s() - gp_cpu0;
      gate_gp_seconds += round_gp_seconds;
      gate_gp_cpu_seconds += round_gp_cpu;
      gate_timing_seconds += timing_seconds;
      ++gate_resumes;
      chains_spread = true;
      plan_recovery_started |= global_recovery || coarse_feedback;
      if (iterations < minimum_steps) {
        throw std::runtime_error("planning GP stopped before its requested minimum iteration count");
      }
      widen(-1);
      if (local_bounds) {
        for (int i = 0; i < design.num_movable; ++i) {
          const double dx = std::abs(design.node_x[i] - before_x[size_t(i)]);
          const double dy = std::abs(design.node_y[i] - before_y[size_t(i)]);
          const double max_x = local_cells[size_t(i)] ? double(plan.tile_width_dbu) * local_tiles : 0;
          const double max_y = local_cells[size_t(i)] ? double(plan.tile_height_dbu) * local_tiles : 0;
          if (dx > max_x + 1e-6 || dy > max_y + 1e-6) {
            throw std::runtime_error(std::format("legroute plan cell {} moved ({}, {}) beyond local bounds ({}, {})", i, dx, dy, max_x, max_y));
          }
          local_moved += dx + dy > 1e-6;
        }
        design.node_boxes = saved_boxes;
      } else if (local_scope) {
        for (int i = 0; i < design.num_movable; ++i) {
          local_moved += local_cells[size_t(i)] && std::abs(design.node_x[i] - before_x[size_t(i)]) + std::abs(design.node_y[i] - before_y[size_t(i)]) > 1e-6;
        }
      }
      design.validate();
      if (live_session) {
        live_session->synchronize(design, control, session_identities(), "plan_physical");
      }
      const double hpwl_after = dp::hpwl(design);
      const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
      std::fprintf(stderr,
                   "legroute plan feedback %u: %zu cells inflated (+%.1f%% area), GP %u iterations, HPWL %.4g -> %.4g, %.1f s "
                   "(route %.1f s, GP resume %.1f s of which timing %.1f s in %u refreshes and cell repulsion "
                   "%.1f s, GP CPU %.1f s)\n",
                   round, inflated, movable_area > 0 ? 100 * added / movable_area : 0.0, iterations, hpwl_before, hpwl_after, seconds, measured_report.seconds,
                   round_gp_seconds, timing_seconds, timing_checkpoints, placed.cell_repulsion_seconds, round_gp_cpu);
      if (!round_dir.empty()) {
        std::ofstream report(round_dir + "/feedback.json");
        report << std::format(
            R"({{"inflated_cells":{},"added_area_ratio":{},"gp_iterations":{},"timing_checkpoints":{},"hpwl_before":{},"hpwl_after":{},"seconds":{},"local_scope":{},"local_movable_cells":{},"local_moved_cells":{},"bounded_local_motion":{},"gp_virtual_region_nodes":0,"gp_physical_nodes":{},"gp_original_nets":{},"gp_node_bounds":{}}})",
            inflated, movable_area > 0 ? added / movable_area : 0.0, iterations, timing_checkpoints, hpwl_before, hpwl_after, seconds, local_scope,
            local_scope ? nearby_cells : 0, local_moved, local_bounds, design.node_x.size(), design.flat_net2pin_start.size() - 1, design.node_boxes.size())
               << '\n';
      }
      return false;  // the moved placement has to be measured by the next round
    };
    // Rounds 0..rounds: measure, and while the route does not fit, inflate and resume GP; the last round only
    // measures. The best measured round is installed. On a fixed core (R13) the remaining overflow is reported and
    // placement goes on to the terminal legalizer; a generated core that may grow restarts at a lower utilization.
    const auto run_plan_rounds = [&](dp::Design& design) {
      plan_recovery_started = false;
      plan_selection.emplace(options.legroute_plan.max_degradation);
      const auto original_x = design.node_x, original_y = design.node_y;
      size_t best = std::numeric_limits<size_t>::max();
      unsigned selected = 0;
      Legroute_plan_report selected_report;
      bool selected_local_scope = false;
      Legroute_cut_check selected_cut;
      Short_where selected_where;
      unsigned attempts_run = 0;
      std::string stop_reason;
      std::optional<Plan_snapshot> best_plan;
      const auto restore_best = [&] {
        design = best_plan->design;
        final_gp_timing = best_plan->timing;
        detail::install_handoff_io(design, v.fp.terminals, v.terminal_begin, best_plan->signal_pins);
        if (live_session && best_plan->optimizer) {
          live_session->restore(*best_plan->optimizer);
        }
      };
      const auto gate_start = std::chrono::steady_clock::now();
      const double gate_cpu0 = process_cpu_s();
      std::optional<flow_trace::Step> gate_step(std::in_place, "gate");
      for (unsigned round = 0; round <= feedback_rounds; ++round) {
        const bool checking_neighbors = neighbor_trial;
        const bool done = run_plan_round(design, round, round == feedback_rounds, best);
        if (checking_neighbors) {
          neighbor_trial = false;
        }
        ++attempts_run;
        stop_reason = plan_selection->recovery_stop_reason(feedback_rounds, measured_plan_pass);
        if (!plan_selection->last().accepted) {
          // An unsuccessful local move can trip the HPWL guard before GP
          // has even run. Restore the measured placement and let the next
          // round inflate its congested tiles with the original timing.
          if (checking_neighbors && done && best_plan && round + 1 < feedback_rounds) {
            restore_best();
            gate_stop.clear();
            continue;
          }
          if (tile_inflate && !done) {
            continue;  // a worse round: the tile loop inflates further from it; the incumbent stays the best
          }
          break;
        }
        best = plan_residual;
        selected = round;
        best_plan = std::move(measured_plan);
        selected_report = measured_report;
        selected_local_scope = measured_local_scope;
        selected_cut = gate_cut;
        selected_where = gate_where;
        if (done) {
          if (stop_reason.empty()) {
            stop_reason = "no_actionable_recovery";
          }
          break;
        }
      }
      gate_step.reset();
      if (!best_plan) {
        throw std::logic_error("legroute plan did not retain its initial measured pose");
      }
      const double gate_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - gate_start).count();
      const double gate_cpu = process_cpu_s() - gate_cpu0;
      const auto gate_name = tile_inflate ? std::string{"tile"} : std::string{"pressure"};
      // (2.2, item 4) what the gate cost and where it ended, comparable between the loops
      std::fprintf(stderr,
                   "legroute gate: %s loop, %u GP resumes, GP %.1f s of %.1f s, overflow tracks %zu -> %zu (residual %zu -> "
                   "%zu), stop: %s%s%s\n",
                   gate_name.c_str(), gate_resumes, gate_gp_seconds, gate_seconds, gate_first_overflow, selected_report.overflow_tracks, gate_first_residual,
                   best, gate_stop.empty() ? stop_reason.c_str() : gate_stop.c_str(), gate_cut_reason.empty() ? "" : "; cut check: ", gate_cut_reason.c_str());
      std::fprintf(stderr,
                   "legroute gate: time %.1f s (CPU %.1f s): global routes %.1f s, GP resumes %.1f s (CPU %.1f s) of which "
                   "timing refreshes %.1f s, the rest (growth, checks, measures) %.1f s\n",
                   gate_seconds, gate_cpu, gate_route_seconds, gate_gp_seconds, gate_gp_cpu_seconds, gate_timing_seconds,
                   std::max(0.0, gate_seconds - gate_route_seconds - gate_gp_seconds));
      const auto gate_json = std::format(
          R"({{"loop":"{}","resumes":{},"gp_seconds":{},"seconds":{},"cpu_seconds":{},"gp_cpu_seconds":{},"route_seconds":{},"timing_seconds":{},"first_residual":{},"final_residual":{},"first_overflow_tracks":{},"final_overflow_tracks":{},"stop":"{}","cut_bound":"{}","trace":[]}})",
          gate_name, gate_resumes, gate_gp_seconds, gate_seconds, gate_cpu, gate_gp_cpu_seconds, gate_route_seconds, gate_timing_seconds, gate_first_residual,
          best, gate_first_overflow, selected_report.overflow_tracks, gate_stop.empty() ? stop_reason : gate_stop, gate_cut_reason);
      restore_best();
      size_t moved = 0;
      double displacement = 0;
      for (int i = 0; i < design.num_movable; ++i) {
        const double distance = std::abs(design.node_x[i] - original_x[i]) + std::abs(design.node_y[i] - original_y[i]);
        moved += distance > 1e-6;
        displacement += distance;
      }
      std::fprintf(stderr, "legroute plan: selected measured round %u, routing residual %zu, %zu cells moved, displacement %.3f DBU\n", selected, best, moved,
                   displacement);
      const bool overflow_left = best != 0;
      // A larger core gives tracks to nets that overflow or ran out of search. A few nets the plan cannot connect
      // (a pin behind a macro or a blockage) stay disconnected on any core, and a handful of overflowing edges
      // (liteeth: 2 of some 100,000) cost far less than the restarted placement does. Growth needs nets that ran out of
      // search, overflow on at least 0.2% of the plan's edges, or more than a tenth of the nets disconnected (edges with
      // no capacity at all).
      const size_t plan_edges = 2 * size_t(std::max(1, selected_report.cols)) * size_t(std::max(1, selected_report.rows));
      const bool area_helps = selected_report.search_limited > 0 || selected_report.overflow_edges * 500 > plan_edges
                              || selected_report.topology_disconnected * 10 > selected_report.signals;
      // With hard macros a larger core means a new macro plan, and the cells are placed again around macros that moved. Until
      // that restart keeps the better of the two, a macro design continues with the placement it has.
      const bool has_macros = std::any_of(v.cells.begin(), v.cells.end(), [&](const auto& c) {
        const auto m = tech.macros.find(c.macro);
        return m != tech.macros.end() && ph::hard_macro(m->second);
      });
      // Short of tracks: in both directions, overflow on at least short_edges of the direction's gcell edges and a routed
      // demand over capacity of at least short_demand (the whole grid is short, not a pocket), or a tenth of the nets without
      // a route. The core that would fit: the grid's area grown until the worst demand ratio reaches short_demand and the
      // worst cut fits (both fall with the square root of the area at the same netlist).
      const auto shortage = legroute_shortage(selected_report, selected_where.measured ? &selected_cut : nullptr, options.legroute_short_demand,
                                              options.legroute_short_edges, tech.dbu);
      const bool short_h = shortage.short_h, short_v = shortage.short_v, short_nets = shortage.short_nets;
      const bool plan_short = shortage.plan_short;
      const double edges_h = shortage.edges_h, edges_v = shortage.edges_v, demand_h = shortage.demand_h, demand_v = shortage.demand_v;
      const double grid_um2 = shortage.grid_um2, fit_um2 = shortage.fit_um2;
      const bool may_grow = area_helps && !has_macros && options.allow_increase_area && options.generated_core
                            && options.legroute_area_restarts_used < options.legroute_area_restarts;
      // B5: the one definition of "the global router fails" (legroute_failure); growth is the last resort, so a plan
      // that restarts on a larger core has not failed yet
      bool growth_pending = overflow_left && may_grow;
      const bool probe = growth_pending && (dense || options.legroute_pre_growth) && options.legroute_verdict_real;
      std::string_view remap_reason = probe ? "already_fits" : "no_trial";
      std::string probe_report = "null";
      const auto comfort_failure = legroute_failure(selected_report, growth_pending, "comfort");
      // The verdict (owner rules 2026-12-02): the comfort route above steered the rounds; ONE plan at real capacity
      // (real_capacity_options) on the selected round's frame decides whether the global router failed.
      // A pending area restart only needs this check when the pre-growth trial is enabled.
      std::optional<Legroute_plan_report> verdict_report, probed;  // probed: the check failed and asks for a larger core
      decltype(result.buffer_plan) probe_routes;
      double verdict_seconds = 0;
      unsigned repair_passes = 0;
      size_t repair_moved = 0, repair_skipped = 0;
      double repair_displacement = 0, repair_seconds = 0;
      if (options.legroute_verdict_real && (!growth_pending || probe) && best_plan) {
        const auto previous_hints = result.buffer_plan;
        const auto verdict_start = std::chrono::steady_clock::now();
        // the repair's proposal is only computed when the plan has a gcell over a real pin or density capacity
        auto verdict_options = real_capacity_options(best_plan->lopt);
        verdict_options.repair_moves = options.legroute_repair_passes > 0 ? options.legroute_repair_moves : 0;
        verdict_options.repair_reach = options.legroute_repair_reach;
        verdict_options.rescue_pops = options.legroute_rescue_pops;
        verdict_options.extend_repair = options.channel_refine;
        if (options.buffers_after_gr) {
          verdict_options.keep_edge_capacity = true;
          // With the clock already built this verdict's plan is the one realized: a starved tree is funded
          // here. With a late clock the plan on the clock-sited frame does it (clock_sited_buffer_plan).
          verdict_options.fund_deferred_tree = !options.clock_after_gr;
        }
        const auto verdict_plan = [&] {
          // legroute_plan fills nets and cells with emplace: each verdict needs its own hints, or the
          // guides and cell gcells of the plan before a repair pass survive into the accepted plan.
          if (options.buffers_after_gr) {
            result.buffer_plan = std::make_shared<gcell::Hints>();
          }
          return legroute_buffer_verdict(tech, best_plan->frame, best_plan->timing, verdict_options, best_plan->power, best_plan->profile,
                                         options.legroute_plan.net_pops, result.buffer_plan.get());
        };
        {
          const flow_trace::Step verdict_step("verdict");
          verdict_report = verdict_plan();
          verdict_options.open_margins = margins_open = verdict_report->open_margins;
        }
        verdict_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - verdict_start).count();
        if (probe) {
          // The steering route can overflow while the real grid already fits. Try the unchanged
          // winner first. An unsuccessful trial must never leave guides for a different area.
          const auto check = legroute_failure(*verdict_report, false, "real");
          growth_pending = check.failed;
          probe_report = check.json();
          if (growth_pending) {
            probe_routes = std::exchange(result.buffer_plan, previous_hints);
          }
        }
        std::optional<flow_trace::Step> repair_step;
        // The final local repair (legroute.repair): a verdict that fails only on gcells over a real pin or density
        // capacity (a few cells left by the global placement in gcells mostly under a macro halo, or a dense pocket) gets
        // bounded passes of local moves on the selected round, each measured again by the same verdict plan. Global
        // rounds would cost a GP slice each for what a few cell moves clear. Unconnected nets and hard pins require a different repair.
        const bool can_trial = probe && growth_pending && final_timing && control.checkpoint && options.fp_evaluate && !options.native_gp_timing
                               && !options.boundarypins.enabled && options.cell_jump.depth <= 1 && !multirow_cells && !options.handoff_taps;
        const auto pass_limit = probe ? unsigned(can_trial && options.legroute_repair_passes > 0) : options.legroute_repair_passes;
        for (unsigned pass = 1; pass <= pass_limit; ++pass) {
          const auto& r = *verdict_report;
          // A few conflicting tracks need not prevent a local pin or density repair. Price the changed pin
          // accesses against the retained trees and adopt this extra trial only if the whole real verdict passes.
          const bool limited = options.channel_refine && result.buffer_plan && r.only_search_cutoffs() && !r.overflow_tracks;
          const bool mixed = limited || (r.overflow_tracks != 0 && result.buffer_plan && r.overflow_tracks <= options.legroute_repair_passes);
          if ((r.overflow_tracks && !mixed) || (r.unrouted && !limited) || r.hard_pin_full_gcells || (!r.pin_full_gcells && !r.density_full_gcells)
              || r.repairs.empty()) {
            break;
          }
          if (!repair_step) {
            repair_step.emplace("repair");
          }
          const auto repair_start = std::chrono::steady_clock::now();
          std::optional<Timing_feedback> reference;
          std::map<std::string_view, bool> movable;
          if (probe) {
            time_trial(design);
            if (!trial_gp_timing.wns || !trial_gp_timing.tns || !trial_gp_timing.hold_wns) {
              break;
            }
            reference = std::move(trial_gp_timing);
            // Freeze cells with missing setup or hold data, including those with only a
            // ranking estimate. One protected path through the cell vetoes its movement.
            for (const auto& move : r.repairs) {
              if (move.component < best_plan->frame.components.size()) {
                movable.emplace(best_plan->frame.components[move.component].name.view(), false);
              }
            }
            reference->for_each_pin([&](const Pin_label& label, const auto& pin) {
              auto it = movable.find((label.bare() ? label.pin() : label.instance()).view());
              if (it == movable.end()) {
                return;
              }
              const auto positive = [](const auto& value) { return value && std::isfinite(*value) && *value > 0; };
              if (pin.clock || !positive(pin.slack) || !positive(pin.hold_slack)) {
                movable.erase(it);
              } else {
                it->second = true;
              }
            });
          }
          std::vector<std::pair<size_t, Ann_place>> saved_poses;
          size_t applied = 0;
          double pass_displacement = 0;
          for (const auto& move : r.repairs) {
            const size_t c = move.component;
            if (c >= size_t(design.num_movable) || c >= best_plan->frame.components.size()) {
              ++repair_skipped;
              continue;
            }
            if (probe) {
              if (applied == 16) {
                break;
              }
              const auto allowed = movable.find(best_plan->frame.components[c].name.view());
              if (c >= v.cells.size() || v.cells[c].locked || allowed == movable.end() || !allowed->second) {
                ++repair_skipped;
                continue;
              }
            }
            if (!design.node_boxes.empty()) {  // a region-bound cell stays in its region
              const auto& box = design.node_boxes.at(c);
              if (move.x < box.xl || move.x > box.xh || move.y < box.yl || move.y > box.yh) {
                ++repair_skipped;
                continue;
              }
            }
            auto& place = best_plan->frame.components[c].place;
            saved_poses.emplace_back(c, place);
            pass_displacement += double(std::llabs(move.x - place.x) + std::llabs(move.y - place.y));
            place.x = move.x;
            place.y = move.y;
            ++applied;
          }
          if (!applied) {
            break;
          }
          if (probe) {
            // Only the proposed cells move. Freeze all exterior coordinates, pin locations and topology.
            auto local = design;
            for (const auto& [idx, old] : saved_poses) {
              const auto& pose = best_plan->frame.components[idx].place;
              local.node_x[idx] = pose.x;
              local.node_y[idx] = pose.y;
            }
            time_trial(local);
            const auto& old = *reference;
            const auto& now = trial_gp_timing;
            const auto safe = [](const auto& before, const auto& after) {
              return before && after && std::isfinite(*before) && std::isfinite(*after) && *after >= std::min(0.0, *before);
            };
            bool guarded = safe(old.wns, now.wns) && safe(old.tns, now.tns) && safe(old.hold_wns, now.hold_wns)
                           && now.violations <= old.violations && now.electrical_excess <= old.electrical_excess;
            old.for_each_pin([&](const auto& label, const auto& pin) {
              const auto* current = now.find_label(label);
              if ((pin.slack && (!current || !safe(pin.slack, current->slack))) || (pin.hold_slack && (!current || !safe(pin.hold_slack, current->hold_slack)))) {
                guarded = false;
              }
            });
            if (guarded) {
              auto hints = options.buffers_after_gr ? std::make_shared<gcell::Hints>() : nullptr;
              auto candidate = legroute_buffer_verdict(tech, best_plan->frame, now, verdict_options, best_plan->power, best_plan->profile,
                                                       options.legroute_plan.net_pops, hints.get());
              if (!legroute_failure(candidate, false, "real").failed) {
                growth_pending = false;
                result.buffer_plan = std::move(hints);
                verdict_report = std::move(candidate);
                final_gp_timing = best_plan->timing = now;
              }
            }
            if (growth_pending) {
              for (const auto& [idx, pose] : saved_poses) {
                best_plan->frame.components[idx].place = pose;
              }
              repair_seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - repair_start).count();
              break;
            }
          } else if (mixed) {
            auto candidate_options = verdict_options;
            candidate_options.retained_guides = result.buffer_plan;
            auto hints = std::make_shared<gcell::Hints>();
            auto candidate = legroute_buffer_verdict(tech, best_plan->frame, best_plan->timing, candidate_options, best_plan->power, best_plan->profile,
                                                     options.legroute_plan.net_pops, hints.get());
            std::fprintf(stderr, "legroute mixed repair: %zu cell moves, overflow %zu -> %zu tracks, pin-full %zu -> %zu gcells, unrouted %zu -> %zu nets\n",
                         applied, r.overflow_tracks, candidate.overflow_tracks, r.pin_full_gcells, candidate.pin_full_gcells, r.unrouted, candidate.unrouted);
            if (legroute_failure(candidate, false, "real").failed) {
              for (const auto& [idx, pose] : saved_poses) {
                best_plan->frame.components[idx].place = pose;
              }
              repair_seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - repair_start).count();
              break;
            }
            result.buffer_plan = std::move(hints);
            verdict_report = std::move(candidate);
          }
          for (const auto& saved : saved_poses) {
            const auto c = saved.first;
            const auto& at = best_plan->frame.components[c].place;
            design.node_x[c] = best_plan->design.node_x[c] = at.x;
            design.node_y[c] = best_plan->design.node_y[c] = at.y;
            if (c < v.cells.size()) {
              v.cells[c].place.x = at.x;
              v.cells[c].place.y = at.y;
            }
          }
          repair_displacement += pass_displacement;
          repair_moved += applied;
          ++repair_passes;
          if (!mixed && !probe) {
            verdict_report = verdict_plan();
          }
          verdict_options.open_margins = margins_open = verdict_report->open_margins;
          const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - repair_start).count();
          repair_seconds += s;
          std::fprintf(stderr,
                       "legroute repair %u: moved %zu cells out of gcells over a real pin or density capacity; real capacity "
                       "plan again in %.1f s: %zu overflow tracks, %zu nets not connected, gcells over: pins %zu, density %zu, "
                       "hard pins %zu\n",
                       pass, applied, s, verdict_report->overflow_tracks, verdict_report->unrouted, verdict_report->pin_full_gcells,
                       verdict_report->density_full_gcells, verdict_report->hard_pin_full_gcells);
        }
        if (repair_passes && live_session) {
          live_session->synchronize(design, control, session_identities(), "legroute_repair");
        }
        verdict_seconds += repair_seconds;
        std::fprintf(stderr,
                     "legroute verdict: real capacity plan of round %u in %.1f s: %zu overflow tracks on %zu edges, %zu nets "
                     "not connected, %zu of %zu search-limited nets connected by the rescue (comfort plan: %zu overflow "
                     "tracks, %zu not connected)\n",
                     selected, verdict_seconds, verdict_report->overflow_tracks, verdict_report->overflow_edges, verdict_report->unrouted,
                     verdict_report->rescue_connected, verdict_report->rescue_attempts, selected_report.overflow_tracks, selected_report.unrouted);
      }
      if (growth_pending) {
        if (probe && verdict_report) {
          remap_reason = !options.growth_remap ? "provider_or_policy"
                         : options.completed_stage != Placement_stage::final || options.timing_seed || options.fp_place || options.retain_placement ? "stage"
                         : options.gui || options.handoff_taps ? "fixed_geometry"
                         : verdict_report->search_limited || verdict_report->topology_disconnected ? "search_or_connectivity"
                         : "local_pressure";
        }
        if (remap_reason == "local_pressure") {
          const auto& route = *verdict_report;
          // Keep the obstructed tile and its immediate neighbors. Avoid a
          // design-wide rewrite for a diffuse capacity shortfall.
          const auto& frame = best_plan->frame;
          std::vector<std::pair<double, size_t>> ranked;
          for (size_t c = 0; c < std::min({frame.components.size(), route.component_pressure.size(), size_t(design.num_movable)}); ++c) {
            if (route.component_pressure[c] > 1 && c < v.cells.size() && !v.cells[c].locked) {
              ranked.emplace_back(-route.component_pressure[c], c);
            }
          }
          if (!ranked.empty()) {
            const auto& center = frame.components[std::min_element(ranked.begin(), ranked.end())->second].place;
            const auto count = std::min<size_t>(ranked.size(), 128);
            std::partial_sort(ranked.begin(), ranked.begin() + static_cast<ptrdiff_t>(count), ranked.end());
            for (size_t k = 0; k < count && pressure_cells.size() < 64; ++k) {
              const auto& cell = frame.components[ranked[k].second];
              if (std::abs(cell.place.x - center.x) <= 2 * route.tile_width_dbu && std::abs(cell.place.y - center.y) <= 2 * route.tile_height_dbu) {
                pressure_cells.emplace(cell.name.str());
              }
            }
          }
          for (const auto& move : route.repairs) {
            if (pressure_cells.size() >= 64) {
              break;
            }
            if (move.component < frame.components.size() && move.component < v.cells.size() && !v.cells[move.component].locked) {
              pressure_cells.emplace(frame.components[move.component].name.str());
            }
          }
          if (pressure_cells.size() < 2) {
            remap_reason = "no_local_cone";
          }
        }
        probed = std::exchange(verdict_report, std::nullopt);  // preserve the comfort result and the original area decision on a failed trial
      }
      const auto failure = verdict_report ? legroute_failure(*verdict_report, false, "real") : comfort_failure;
      // The late realization builds on this round. continue_on_failure (debugging) routes a failed gate anyway, so the
      // realization takes it too when every net has a global route; the failure stays reported.
      result.stable_global_route
          = verdict_report.has_value() && !growth_pending && (!failure.failed || (options.legroute_continue_on_failure && verdict_report->unrouted == 0));
      if (learn_gate && options.legroute_plan.save_history && verdict_report && !growth_pending && !selected_fit.empty()) {
        std::error_code ec;
        fs::create_directories(fs::path(gate_file).parent_path(), ec);
        if (!ec) {
          ec = file_utils::write_file_atomic(gate_file, failure.failed ? std::string_view{} : std::string_view{selected_fit});
        }
        if (ec) {
          diag::warn("pass.place", "plan-history", "io").msg("Could not save routing history {}: {}", gate_file, ec.message()).emit();
        }
      }
      const bool failure_stops = failure.failed && !options.legroute_continue_on_failure;
      if (verdict_report) {
        std::fprintf(stderr, "legroute gate: comfort plan (reported, not judged): %s\n", comfort_failure.line().c_str());
      }
      std::fprintf(stderr, "legroute gate: %s%s\n", failure.line().c_str(),
                   !failure.failed                        ? ""
                   : options.legroute_continue_on_failure ? "; synth.place.legroute.continue_on_failure: the flow routes it anyway"
                                                          : "; the flow stops before the detailed route");
      const auto box_json = [](const std::array<int, 4>& b) { return std::format("[{},{},{},{}]", b[0], b[1], b[2], b[3]); };
      const auto short_json = std::format(
          R"({{"short":{},"stop":{},"short_h":{},"short_v":{},"short_nets":{},"overflow_edges_share_h":{},"overflow_edges_share_v":{},"demand_ratio_h":{},"demand_ratio_v":{},"demand_measured":{},"span_ratio_h":{},"span_ratio_v":{},"cut_ratio":{},"cut_vertical":{},"cut_index":{},"cut_nets":{},"cut_tracks":{},"hot_share":{},"overflow_tracks_h":{},"overflow_tracks_v":{},"overflow_box_h":{},"overflow_box_v":{},"unrouted":{},"signals":{},"threshold_edges":{},"threshold_demand":{},"grid_um2":{},"fit_um2":{},"fit_ratio":{}}})",
          plan_short, failure_stops, short_h, short_v, short_nets, edges_h, edges_v, demand_h, demand_v, selected_where.measured, selected_cut.span_ratio_h,
          selected_cut.span_ratio_v, selected_cut.cut_ratio, selected_cut.cut_vertical, selected_cut.cut_index, selected_cut.cut_nets, selected_cut.cut_tracks,
          selected_cut.hot_share, selected_report.overflow_tracks_h, selected_report.overflow_tracks_v, box_json(selected_where.box_h),
          box_json(selected_where.box_v), selected_report.unrouted, selected_report.signals, options.legroute_short_edges, options.legroute_short_demand,
          grid_um2, fit_um2, fit_um2 / std::max(1e-9, grid_um2));
      std::fprintf(stderr,
                   "legroute plan: short of tracks: %s (overflow on %.2f%% H / %.2f%% V of the edges, routed demand H %.3f V %.3f, "
                   "worst %s cut %.3f, %zu of %zu nets without a route); the core that would fit: %.0f um2 (%.2f times the grid's "
                   "%.0f um2)%s\n",
                   plan_short ? "yes" : "no", 100 * edges_h, 100 * edges_v, demand_h, demand_v, selected_cut.cut_vertical ? "column" : "row",
                   selected_cut.cut_ratio, selected_report.unrouted, selected_report.signals, fit_um2, fit_um2 / std::max(1e-9, grid_um2), grid_um2, "");
      if (!options.output_dir.empty() && plan_short) {
        std::ofstream report(options.output_dir + "/short_of_tracks.json");
        report << short_json << '\n';
      }
      // Automatic area search needs a strict pass even for a shortfall
      // too small to trigger the normal fixed-utilization growth heuristic.
      const bool failed_point = dense && options.area_search && verdict_report && failure.failed;
      if (!options.output_dir.empty()) {
        std::ofstream report(options.output_dir + "/legroute_plan_selection.json");
        report << std::format(
            R"({{"selected_round":{},"rounds_run":{},"stop_reason":"{}","routing_residual":{},"unresolved_and_overflow":{},"moved_cells":{},"displacement_dbu":{},"overflow_left":{},"outcome":"{}","local_scope":{},"gate":{},)",
            selected, attempts_run, stop_reason, best, selected_report.unrouted + selected_report.overflow_tracks, moved, displacement, overflow_left,
            failed_point               ? "area_restart"
            : dense && verdict_report  ? (failure.failed ? "continued_with_overflow" : "fits")
            : !overflow_left           ? "fits"
            : probe && !growth_pending ? "growth_avoided"
            : may_grow                 ? "area_restart"
                                       : "continued_with_overflow",
            selected_local_scope, gate_json)
               << (dense ? std::format(R"("dense":{{"net_pops":{},"global_rounds":{},"minimum_cut_overflow":{}}},)",
                                       std::min(options.legroute_plan.net_pops, options.legroute_plan.route_net_pops),
                                       std::min(options.legroute_options.global_rounds, 2u), selected_cut.minimum_overflow)
                         : "")
               << (learn_gate ? std::format(R"("history_hit":{},)", fit_hit) : "")
               << std::format(
                      R"("pre_growth":{{"tried":{},"avoided":{},"requested_utilization":{},"seconds":{},"initial":{},"remap_reason":"{}","pressure_cells":{}}},)",
                      probe, probe && !growth_pending, options.utilization * options.area_step, probe ? verdict_seconds : 0., probe_report, remap_reason,
                      pressure_cells.size())
               << "\"short\":" << short_json << ",\"failure\":" << failure.json() << ",\"comfort_failure\":" << comfort_failure.json() << ",\"verdict\":"
               << (verdict_report ? std::format(R"({{"model":"real","seconds":{},"plan":{}}})", verdict_seconds, legroute_plan_json(*verdict_report))
                                  : std::string(R"({"model":"comfort"})"))
               << std::format(R"(,"repair":{{"passes":{},"moved":{},"skipped":{},"displacement_dbu":{},"seconds":{}}})", repair_passes, repair_moved,
                              repair_skipped, repair_displacement, repair_seconds)
               << ',' << legroute_plan_json(selected_report).substr(1) << '\n';
        if (!report) {
          throw std::runtime_error("cannot write legroute plan selection");
        }
      }
      if (const auto& judged = probed ? probed : verdict_report; options.difficulties && judged && !options.timing_seed) {
        const auto color = [&](size_t i) -> std::string {
          if (i >= v.cells.size()) {
            return {};
          }
          const auto& cell = v.cells[i];
          return gu::Color_group::has(cell.node) ? std::string(gu::Color_group::text(cell.node)) : cell.block.str();
        };
        const bool failed = (probed || failure.failed) && !options.legroute_continue_on_failure;
        options.difficulties->planned(best_plan->frame, tech, *judged, failed, attempts_run, color, (probed ? probe_routes : result.buffer_plan).get());
      }
      plan_outcome = Plan_outcome{selected,        attempts_run,    moved,          selected_report,
                                  gate_resumes,    gate_gp_seconds, gate_seconds,   gate_stop.empty() ? stop_reason : gate_stop,
                                  gate_cut_reason, short_json,      failure.json(), comfort_failure.json(),
                                  verdict_seconds};
      if (failed_point) {
        if (options.calibration && best_plan) {
          options.calibration->observe_congestion(best_plan->frame, verdict_report->component_pressure, verdict_report->component_hot_distance);
        }
        Placement_area_restart restart(options.utilization * options.area_step, options.density);
        restart.routing = true;
        throw restart;
      }
      if (!overflow_left || (probe && !growth_pending)) {
        return;
      }
      const auto why = std::format(
          "the best measured round ({}) still has {} overflow tracks on {} edges (horizontal {}, vertical {}) and {} "
          "unresolved nets, {} maze attempts reached the search limit, {} topology-disconnected nets",
          selected, selected_report.overflow_tracks, selected_report.overflow_edges, selected_report.overflow_tracks_h, selected_report.overflow_tracks_v,
          selected_report.unrouted, selected_report.search_limited, selected_report.topology_disconnected);
      if (!may_grow) {
        // No core growth (R13, or legroute.area_restarts used up): keep the best measured round, report what could
        // not be fixed and legalize it.
        std::fprintf(stderr, "legroute plan: %s; %s, so placement continues to the terminal legalizer with that round\n", why.c_str(),
                     !area_helps  ? "too little for a larger core to pay"
                     : has_macros ? "a larger core would place the macros again"
                     : options.allow_increase_area && options.generated_core
                         ? std::format("legroute.area_restarts ({}) is used up", options.legroute_area_restarts).c_str()
                         : "the core is fixed");
        return;
      }
      verify_physical_gp_input(design);
      const double utilization = options.utilization * options.area_step;
      std::fprintf(stderr, "legroute plan: %s; retained global placement retries at utilization %.3f\n", why.c_str(), utilization);
      Placement_area_restart restart(utilization, std::min(options.density, utilization + .05));
      restart.routing = true;
      if (pressure_cells.size() >= 2) {
        // Finish the provisional frame and its RC before opening a private
        // replacement. Live GP arrays still index the original cells here.
        pending_growth = restart;
        return;
      }
      throw restart;
    };
    if (live_session && control.checkpoint) {
      session_checkpoint = [&](const dp::Design& physical, int iteration) {
        macro_checkpoint_forced = true;
        return control.checkpoint(physical, iteration);
      };
    }
    bool seeded_quadratically = false, seeded_ware = false;
    bool macro_start_swapped = false;
    bool chunk_fence_logged = false;
    const auto run_main_gp = [&] {
      // A staged final cell pass starts from the macro-stage pose (restart_seed); only quadratic_seed_macro=final/both
      // or a quick macro stage (after_quick_solve) seeds it. quadratic_seed_macro=final skips the macro-stage seed.
      const bool seed_macro_stage = options.completed_stage == Placement_stage::macro;
      Learned_start init;
      init.apply(v, tech, learned);
      // synth.place.macro.affinity: dataflow pair anchors between the movable macros, traced again after make_arrays
      // rebuilt the design (a retry), which drops them.
      if (seed_macro_stage && options.macro_affinity.enabled && movable_macros && v.design.pair_anchors.empty()) {
        install_macro_affinity(v, options);
      }
      // synth.place.macro.start_swap=A,B (diagnostic): the two macros trade centers before the macro stage's quadratic
      // seed and GP; both stay movable.
      if (seed_macro_stage && !movable_bank && !options.macro_start_swap.first.empty() && !macro_start_swapped) {
        macro_start_swapped = true;
        int a = -1, b = -1;
        for (int i = 0; i < v.design.num_movable && i < static_cast<int>(v.cells.size()); ++i) {
          a = v.cells[i].name == options.macro_start_swap.first ? i : a;
          b = v.cells[i].name == options.macro_start_swap.second ? i : b;
        }
        if (a < 0 || b < 0) {
          std::fprintf(stderr, "macro start swap: %s or %s is not a movable macro of the macro stage; nothing swapped\n",
                       options.macro_start_swap.first.c_str(), options.macro_start_swap.second.c_str());
        } else {
          auto& d = v.design;
          const auto center = [&](int i) { return std::pair{d.node_x[i] + d.node_size_x[i] / 2, d.node_y[i] + d.node_size_y[i] / 2}; };
          const auto put = [&](int i, std::pair<double, double> c) {
            d.node_x[i] = std::clamp(c.first - d.node_size_x[i] / 2, double(d.layout.xl), double(d.layout.xh) - d.node_size_x[i]);
            d.node_y[i] = std::clamp(c.second - d.node_size_y[i] / 2, double(d.layout.yl), double(d.layout.yh) - d.node_size_y[i]);
          };
          const auto ca = center(a), cb = center(b);
          put(a, cb);
          put(b, ca);
          std::fprintf(stderr, "macro start swap: %s (%.0f,%.0f) <-> %s (%.0f,%.0f)\n", v.cells[a].name.c_str(), ca.first, ca.second, v.cells[b].name.c_str(),
                       cb.first, cb.second);
        }
      }
      if (const auto count = fence_chunk_origins(v, true); count && !chunk_fence_logged) {
        chunk_fence_logged = true;
        diag::outcome("pass.place", "chunk-fence", "progress")
            .msg("placement fences {} movable cells and macros across {} chunks", count, v.chunk_homes->regions.size())
            .emit();
      }
#ifdef DREAMPLACE_NATIVE_PIN_TIMING_API
      if (options.timing_pull > 0 && !options.reader_pulls.empty() && !options.timing_seed && !options.previous && control.max_iterations > 0
          && !v.design.pin_timing) {
        // Global placement and its seed know the slow paths of the timing before them. An edit of a placement and a pass without a step
        // of global placement keep the weights they are given: those are from the timing of that placement.
        std::vector<double> share(v.pins.size(), 0);
        for (size_t pin = 0; pin < v.pins.size(); ++pin) {
          if (const auto found = options.reader_pulls.find(v.pins[pin].label()); found != options.reader_pulls.end()) {
            share[pin] = found->second;
          }
        }
        v.design.pin_timing = pull_readers(v.design, share, options);
        std::ranges::fill(v.design.net_weights, 1.);
        weight_crossings(v, v.design.net_weights);
      }
#endif
      if (!macro_plan && options.quadratic_seed_rounds && control.max_iterations > 0 && !seeded_quadratically && !macro_active && (!v.centroids || learned)
          && !options.previous && !options.timing_seed && !options.placement_area_resume && options.seed_file.empty()
          && (options.quadratic_seed_handoff || !options.restart_seed || options.cell_stage)
          && !(seed_macro_stage && options.quadratic_seed_macro == "final")) {
        const bool move_macros = seed_macro_stage && !movable_bank && options.quadratic_seed_macro == "macros";
        {
          const flow_trace::Step seed_step("seed");
          quadratic_seed(v.design, options.quadratic_seed_rounds, move_macros, options.quadratic_seed_clock, init.anchors);
        }
        seeded_quadratically = true;
        std::fprintf(stderr, "placement: %u quadratic seed rounds before global placement (%s stage%s)\n", options.quadratic_seed_rounds,
                     seed_macro_stage ? "macro" : "final", move_macros ? ", movable macros included" : "");
      }
      if (options.ware_seed && !seeded_ware && !seed_macro_stage && !macro_active && !v.centroids && control.max_iterations > 0
          && !options.previous && !options.timing_seed && !options.placement_area_resume && !options.restart_seed && options.seed_file.empty()) {
        seeded_ware = true;
        auto& d = v.design;
        std::map<std::string_view, std::vector<ware::Site>> groups;
        for (int i = 0; i < d.num_movable && i < static_cast<int>(v.cells.size()); ++i) {
          if (d.node_macro[i] || d.legalization_fixed(i) || (!init.anchors.empty() && init.anchors[i]) || v.cells[i].node.is_invalid()) {
            continue;
          }
          auto slot = v.cells[i].node.attr(attrs::ware_slot);
          if (!slot.has()) {
            continue;
          }
          auto name = v.cells[i].name.view();
          auto pos = name.find_last_of("./");
          groups[name.substr(0, pos == std::string_view::npos ? 0 : pos)].push_back(
              {i, slot.get(), d.node_x[i], d.node_y[i], d.node_size_x[i], d.node_size_y[i]});
        }
        // Use the same starting pose for every occurrence. Accumulate
        // boundary nets before moving any cell. Each sink contributes
        // one share of the net weight, including on a broadcast bus.
        if (!groups.empty()) {
          std::vector<ware::Site*> by_node(d.node_x.size(), nullptr);
          std::vector<const std::vector<ware::Site>*> owner(d.node_x.size(), nullptr);
          for (auto& [name, sites] : groups) {
            for (auto& ware_site : sites) {
              by_node[ware_site.index] = &ware_site;
              owner[ware_site.index] = &sites;
            }
          }
          for (size_t net = 0; net + 1 < d.flat_net2pin_start.size(); ++net) {
            const auto start = d.flat_net2pin_start[net], end = d.flat_net2pin_start[net + 1];
            if (end <= start + 1 || d.net_weights[net] <= 0) {
              continue;
            }
            const double weight = double(d.net_weights[net]) / (end - start - 1);
            auto attract = [&](int node, int pin) {
              if (auto* ware_site = by_node[node]) {
                auto other = d.pin2node[pin];
                ware_site->external_x += weight * (d.node_x[other] + d.pin_offset_x[pin]);
                ware_site->external_y += weight * (d.node_y[other] + d.pin_offset_y[pin]);
                ware_site->weight += weight;
              }
            };
            const auto source_pin = d.flat_net2pin[start], driver = d.pin2node[source_pin];
            for (auto j = start + 1; j < end; ++j) {
              const auto sink_pin = d.flat_net2pin[j], sink = d.pin2node[sink_pin];
              if (owner[driver] != owner[sink]) {
                attract(driver, sink_pin);
                attract(sink, source_pin);
              }
            }
          }
        }
        for (auto& [name, sites] : groups) {
          ware::arrange(sites, d.layout.xl, d.layout.yl, d.layout.xh, d.layout.yh);
          for (const auto& ware_pos : sites) {
            const auto i = ware_pos.index;
            double xl = d.layout.xl, yl = d.layout.yl, xh = d.layout.xh - ware_pos.width, yh = d.layout.yh - ware_pos.height;
            if (!d.node_boxes.empty()) {
              auto& box = d.node_boxes[i];
              xl = std::max(xl, double(box.xl));
              yl = std::max(yl, double(box.yl));
              xh = std::min(xh, double(box.xh));
              yh = std::min(yh, double(box.yh));
            }
            if (xl <= xh && yl <= yh) {
              d.node_x[i] = std::clamp(ware_pos.x, xl, xh);
              d.node_y[i] = std::clamp(ware_pos.y, yl, yh);
            }
          }
        }
        if (!groups.empty()) {
          diag::stat("pass.place", "ware-seed", "progress").msg("initialized {} movable ware groups", groups.size()).emit();
        }
      }
      if (learned && !options.output_dir.empty()) {
        fs::create_directories(options.output_dir);
        std::ofstream report(options.output_dir + "/learned_seed.json");
        report << std::format(R"({{"movable_macros":{},"fixed_macros":{},"flops":{},"cells":{},"fixed_ios":{},"quadratic_rounds":{}}})", init.macros,
                              singleton.size(), init.flops, init.cells, std::ranges::count_if(v.fp.terminals, [](const auto& t) { return !movable_io(t); }),
                              seeded_quadratically ? options.quadratic_seed_rounds : 0)
               << '\n';
        if (!report) {
          throw std::runtime_error("cannot write learned seed report");
        }
      }
      trace_macros(v.design, "seed");
      // synth.place.macro.start_def: the macro stage's starting pose (seeded macros, cells after the quadratic seed)
      if (seed_macro_stage && options.macro_start_def && !options.output_dir.empty() && (learned || !fs::exists(options.output_dir + "/start.def"))) {
        ph::Floorplan frame;
        snapshot_frame(frame, v);
        // the solver's pose (snapshot_frame keeps the view's own placement status)
        for (size_t i = 0; i < frame.components.size() && i < v.design.node_x.size(); ++i) {
          auto& place = frame.components[i].place;
          place.x = std::llround(v.design.node_x[i]);
          place.y = std::llround(v.design.node_y[i]);
          if (!v.design.node_orientation.empty()) {
            place.orientation = physical_orientation(v.design.node_orientation[i]);
          }
          if (place.status == Status::UNPLACED) {
            place.status = Status::PLACED;
          }
        }
        for (size_t i = 0; i < frame.terminals.size() && v.terminal_begin + i < v.design.node_x.size(); ++i) {
          frame.terminals[i].x = std::llround(v.design.node_x[v.terminal_begin + i]);
          frame.terminals[i].y = std::llround(v.design.node_y[v.terminal_begin + i]);
        }
        ph::write_def(frame, options.output_dir + "/start.def");
      }
      if (macro_plan) {
        diag::outcome("pass.place", "chunk-macro", "progress").msg("macro_plan runs {} independent chunk placements", macro_plan->plan.chunks.size()).emit();
        std::function<void(const dp::Design&)> observe;
        if (trace_macro_poses || measure_macro_gp) {
          observe = [&](const dp::Design& physical) {
            // Workers legalize independently. Their assembled pre-snap pose is the
            // one frame where boundary nets and all their pins can be timed together.
            if (measure_macro_gp) {
              save_macro_gp_timing = true;
              control.checkpoint(physical, control.max_iterations);
              save_macro_gp_timing = false;
            }
            if (trace_macro_poses) {
              trace_macros(physical, "gp");
            }
          };
        }
        auto placed = macro_plan->place(v.design, control, observe);
        diag::stat("pass.place", "chunk-macro", "progress")
            .msg("macro_plan finished {} chunks, largest parallel batch {}", macro_plan->plan.chunks.size(), macro_plan->peak_batch)
            .emit();
        return placed;
      }
      if (!options.ware_as_macro.empty() && seed_macro_stage && defer_macro_cells && !options.gui && !live_session && !macro_active
          && !options.macro_untangle_rounds) {
        if (auto grouped = place_ware_macros(v, control, options)) {
          return std::move(*grouped);
        }
      }
      if (!live_session) {
        return gui_native_place(v.design, control, options, [&] { return standalone_hints && placement_hints && !placement_hints->has_pull_hints(); });
      }
      auto gp = control;
      gp.legalize = gp.detailed_place = gp.macro_only_legalize = false;
      const bool resume = options.placement_area_resume && live_session->live() && !terminal_active;
      // The partial-size memory schedule (vanished_memory) belongs to the one cold final solve. Every control derived
      // later (the session's one-step seed, gate resumes, corrections, zero-step finishes) continues that pose with
      // full-size memories; the native placer refuses a schedule that cannot settle within the control's steps.
      const auto full_memories = [](dp::Options& c) {
        c.vanished_memory = false;
        c.vanished_memory_local_floor = 0;
        c.vanished_memory_initial_scale = .6;
        c.vanished_memory_growth_iterations = 25;
        c.vanished_memory_start = 70;
      };
      if (resume) {
        full_memories(gp);
        full_memories(control);
      }
      if (options.gui && !resume) {
        // The interactive session's GP is the native owner's (snapshot, fork and optimizer continuation); the plan
        // rounds then open the retained session on its converged positions (their first advance starts it there).
        auto placed = gui_native_place(v.design, gp, options, [&] { return standalone_hints && placement_hints && !placement_hints->has_pull_hints(); });
        full_memories(control);
        return placed;
      }
      if (!resume) {
        // A main GP is an ordinary native solve; the retained session then restarts on its converged pose (a one-step
        // advance creates the optimizer and the session is re-anchored on the solved pose, publishing the layout,
        // identities and fixed bodies the later stages continue from). A session-owned solve loses the solver's post-density record
        // (no retained sample may replace a drifted iterate under an external continuation): on vortex it ran to the 1500-step cap
        // at 0.285 density overflow, where the plain solve settles at 0.097 in 460 steps, and the plan then routed (and spread)
        // that unconverged placement for two hours at -2.7 ns.
        auto solved = gui_native_place(v.design, gp, options, [&] { return standalone_hints && placement_hints && !placement_hints->has_pull_hints(); });
        full_memories(control);
        full_memories(gp);  // the retained session continues with full-size memories
        // A cold optimizer is created by its first step: one step from the converged pose, no hooks.
        auto seed = gp;
        seed.max_iterations = seed.schedule_iterations = 1;
        seed.min_iterations = seed.min_slice_iterations = 0;
        seed.checkpoint = {};
        seed.before_legalize = {};
        seed.after_macro_legalize = {};
        seed.observer = {};
        if (gp.max_iterations > 0) {  // a zero-step stage leaves the session as it was, as the session-owned solve did
          // A session retained from an earlier stage restarts on the new solve: its fixed bodies may have moved since.
          if (live_session->live()) {
            live_session->restore({});
          }
          const auto solved_x = v.design.node_x, solved_y = v.design.node_y;
          live_session->advance(v.design, seed, session_identities(), "global_placement", 0, session_identities);
          // The seeding step only creates the optimizer: the placement stays the native solve's, and the retained
          // session is re-anchored on it.
          v.design.node_x = solved_x;
          v.design.node_y = solved_y;
          live_session->synchronize(v.design, gp, session_identities(), "global_placement_pose");
        }
        return solved;
      }
      unsigned minimum = 0;
      bool remap_recovery = false;
      if (resume) {
        // A new macro plan already supplied cells spread around its new fixed
        // bodies. Keep that candidate; ordinary core growth spreads old cells.
        const auto seeded = options.placement_macro_replan ? 0 : live_session->seed_movable(v.design, session_identities());
        remap_recovery = !options.placement_macro_replan && seeded * 10 < size_t(v.design.num_movable) * 7;
        minimum = std::max(50u, options.legroute_plan.min_iterations);
        // Give placement time to spread into the larger core while holding the existing wiring close to its previous length.
        gp.max_iterations = gp.schedule_iterations = int(std::max({minimum, options.legroute_plan.iterations, 400u}));
        gp.min_iterations = int(minimum);
        verify_physical_gp_input(v.design);
        if (!options.output_dir.empty()) {
          std::ofstream report(options.output_dir + "/legroute_area_gp_input.json");
          report << std::format(
              R"({{"virtual_region_nodes":0,"physical_nodes":{},"original_nets":{},"node_bounds":{},"region_seed_ignored":true,"minimum_steps":{}}})",
              v.design.node_x.size(), v.design.flat_net2pin_start.size() - 1, v.design.node_boxes.size(), minimum);
        }
        // Large remaps are not settled placements: new cells need full motion
        // and a fresh smoothing/penalty schedule in the same live optimizer.
        gp.fillers_in_whitespace = true;
        gp.hold_overflow = !remap_recovery;
        gp.post_density_factor = 0;
        if (!remap_recovery) {
          gp.wirelength_gamma_start = gp.wirelength_gamma_end;
          gp.max_step = std::min(gp.max_step, .05);
        } else {
          gp.density_weight_seed.reset();
        }
        if (session_checkpoint) {
          gp.checkpoint = session_checkpoint;
          // A few refreshes over the slice (4 by default), not one every 5 steps: each is a full ranking STA, and a
          // 400-step resume refreshed the weights 80 times.
          gp.checkpoint_interval
              = int(options.legroute_plan.timing_interval ? options.legroute_plan.timing_interval : unsigned(std::max(5, gp.max_iterations / 4)));
          gp.checkpoint_start = 0;
          gp.checkpoint_final = true;
          // A warm recovery slice needs periodic ranking even if the original
          // solve consumed its density milestones or still exceeds them.
          gp.checkpoint_after_density = false;
          gp.checkpoint_overflow_milestones.clear();
        }
        std::fprintf(stderr, "legroute area resume: %zu cells seeded, %d GP steps, utilization %.4f density %.4f\n", seeded, gp.max_iterations,
                     options.utilization, gp.target_density);
        if (options.placement_macro_replan) {
          std::fprintf(stderr, "legroute area resume: retaining the fresh macro-plan cell seed\n");
        }
      }
      return live_session->advance(v.design, gp, session_identities(), resume ? "area_resume" : "global_placement", minimum, session_identities,
                                   options.placement_area_resume && options.placement_macro_replan, remap_recovery);
    };
    // macro.pdn=auto: keep the exact legalization input (after every pre-legalization hook) so a macro legalization
    // that fails with the PDN channel can be retried from the same pose at the next weaker level.
    const bool pdn_degradable
        = !live_session && control.legalize && options.macro_pdn == "auto" && v.pdn_level + 1 < v.pdn_ladder.size()
          && std::any_of(v.design.node_macro.begin(), v.design.node_macro.begin() + v.design.num_movable, [](auto macro) { return macro != 0; });
    gui_attach(control, options, v, tech, result, options.completed_stage == Placement_stage::macro ? "macro" : "final", gui_intent(control));
    // A placed input DEF can provide a second starting point when GP collapses a dense
    // macro array. Keep every hard constraint; this is only a legalizer restart.
    std::map<int, std::array<double, 2>> imported_starts;
    if (chunk_seeded && control.legalize && !live_session && !options.own_frame && imported_frame && !options.restart_seed) {
      for (const auto& c : imported_frame->components) {
        if (c.place.status != Status::PLACED) {
          continue;
        }
        auto it = v.cell.find(c.name);
        if (it == v.cell.end() || it->second >= size_t(v.design.num_movable)) {
          continue;
        }
        const auto i = it->second;
        if (v.design.node_macro[i] && !v.design.legalization_fixed(i) && c.macro == v.cells[i].macro && !ph::swaps_axes(c.place.orientation)
            && !ph::swaps_axes(v.cells[i].place.orientation)) {
          imported_starts.emplace(int(i), std::array{double(c.place.x), double(c.place.y)});
        }
      }
    }
    // The retry must keep edits and restored anchors delivered by the GUI gate.
    std::optional<dp::Design> pdn_legalize_input;
    if (trace_macro_poses) {
      const auto prior = control.before_legalize;
      control.before_legalize = [&, prior](dp::Design& physical) {
        if (prior) {
          prior(physical);
        }
        trace_macros(physical, "gp");
      };
    }
    if (pdn_degradable || !imported_starts.empty()) {
      const auto prior = control.before_legalize;
      control.before_legalize = [&, prior](dp::Design& physical) {
        if (prior) {
          prior(physical);
        }
        pdn_legalize_input = physical;
      };
    }
    auto retry_imported = [&](dp::Design& input) {
      for (const auto& [i, xy] : imported_starts) {
        if (!input.legalization_fixed(i)) {
          input.node_x[i] = xy[0];
          input.node_y[i] = xy[1];
        }
      }
      v.design = std::move(input);
      auto retry = control;
      retry.max_iterations = 0;
      retry.before_legalize = {};
      anchor_final_override = nullptr;
      livehd::diag::warn("pass.place", "macro-restart", "unsupported")
          .msg("retrying macro legalization from {} imported PLACED starts at the same halo and channel", imported_starts.size())
          .emit();
      return dreamplace(v.design, retry);
    };
    try {
      if (control.legalize && !control.macro_only_legalize) {
        require_single_row_cell_legalization(v.design);
      }
      metrics = run_main_gp();
    } catch (const Chunk_placement_error&) {
      throw;
    } catch (const std::runtime_error& error) {
      if (macro_legalization_failure(error) && pdn_legalize_input && !pdn_degradable) {
        metrics = retry_imported(*pdn_legalize_input);
      } else if (macro_legalization_failure(error) && pdn_legalize_input) {
        // Degrade one level at a time (gap -> align -> off), each attempt legalizing the same GP pose with the
        // weaker channel; the first level that legalizes stays for the rest of the placement.
        auto input = std::move(*pdn_legalize_input);
        pdn_legalize_input.reset();
        bool legal = false;
        while (!legal && v.pdn_level + 1 < v.pdn_ladder.size()) {
          const auto& failed = v.pdn_ladder[v.pdn_level];
          v.pdn_attempts.push_back({failed.level, failed.channel_x, failed.channel_y, "legalization_failed"});
          set_pdn_level(v, v.pdn_level + 1);
          std::tie(v.plan_pad_x, v.plan_pad_y) = plan_pad(v, v.channel_x, v.channel_y);
          v.design = input;
          for (int i = 0; i < v.design.num_movable; ++i) {
            if (v.design.node_macro[i] && v.design.placement_mask(i) == dp::PlacementMask::none) {
              // the pose keeps each macro's body where GP put it; only the reserved pad shrinks
              v.design.node_halo_x[i] = double(std::max(v.halo_x, v.plan_pad_x));
              v.design.node_halo_y[i] = double(std::max(v.halo_y, v.plan_pad_y));
            }
          }
          livehd::diag::warn("pass.place", "macro-pdn", "unsupported")
              .msg(
                  "macro.pdn=auto: macro legalization failed with the {} channel ({:.2f} x {:.2f} um); retrying with the {} "
                  "channel ({:.2f} x {:.2f} um)",
                  pg_macro_level_name(failed.level), double(failed.channel_x) / tech.dbu, double(failed.channel_y) / tech.dbu,
                  pg_macro_level_name(v.pdn_ladder[v.pdn_level].level), double(v.channel_x) / tech.dbu, double(v.channel_y) / tech.dbu)
              .emit();
          auto retry = control;
          retry.max_iterations = 0;
          retry.before_legalize = {};
          // macro.anchor's final override was armed for the failed level (targets on its channel/lattice); the
          // retry legalizes the captured pose and runs the host chain at the new level.
          anchor_final_override = nullptr;
          try {
            metrics = dreamplace(v.design, retry);
            legal = true;
          } catch (const std::runtime_error& again) {
            if (!macro_legalization_failure(again)) {
              throw;
            }
            if (v.pdn_level + 1 >= v.pdn_ladder.size()) {
              if (imported_starts.empty()) {
                throw;
              }
              // input still carries the level-0 halos (the ladder above edited copies): apply the final level to
              // every movable macro, as each ladder attempt did, not only to the imported starts.
              for (int i = 0; i < input.num_movable; ++i) {
                if ((input.node_macro[i] && input.placement_mask(i) == dp::PlacementMask::none) || imported_starts.contains(i)) {
                  input.node_halo_x[i] = double(std::max(v.halo_x, v.plan_pad_x));
                  input.node_halo_y[i] = double(std::max(v.halo_y, v.plan_pad_y));
                }
              }
              metrics = retry_imported(input);
              legal = true;
            }
          }
        }
      } else if (sat_gp) {
        v.design = *sat_gp;
        auto fallback = control;
        fallback.max_iterations = 0;
        fallback.before_legalize = {};
        // The failed solve may have armed macro.anchor's final override; the
        // fallback legalizes the SAT pose, not the anchor targets.
        anchor_final_override = nullptr;
        sat_retained = 0;
        metrics = dreamplace(v.design, fallback);
      } else {
        if (cache.reused == 0) {
          if (macro_legalization_failure(error) && options.macro_pdn != "auto" && !v.pdn_ladder.empty()
              && v.pdn_ladder[v.pdn_level].level != Pg_macro_level::off) {
            throw std::runtime_error(pdn_legalization_error(v, tech, options, error));
          }
          throw;
        }
        // Changed blocks may need whitespace outside their old anchors. Retry
        // with reusable blocks movable; imported FIXED cells remain fixed.
        for (auto& c : v.cells) {
          c.locked = false;
        }
        cache = {0, hashes.size(), false};
        make_arrays(v, tech);
        // The retry is a fresh solve: restart the macro timing budget and trace.
        macro_checkpoints = 0;
        macro_checkpoint_forced = false;
        macro_timed_positions.clear();
        // make_arrays re-sorted the nodes (and unlocked blocks may add macros): macro.anchor restarts on the new
        // node ids with a fresh refresh clock and history.
        if (macro_anchor) {
          macro_anchor->restart(anchored_macros());
        }
        metrics = run_main_gp();
      }
    }
    // The cells are solved once, for the timing seed when there is one. The stages after it have no history, and the
    // trials of the optimizations start from a placement.
    if (options.difficulties && options.completed_stage == Placement_stage::final && !options.fp_place && !options.previous && !options.warm_refinement) {
      std::vector<Difficulties::Sample> samples;  // up to the one that the solve returned
      for (const auto& s : metrics.history) {
        samples.push_back({s.overflow, s.hpwl / tech.dbu});
        if (s.iteration == metrics.selected_iteration) {
          break;
        }
      }
      const bool roomy = v.calibration && !v.calibration->roomy.empty();
      options.difficulties->solved(samples, control.stop_overflow, roomy ? std::optional(v.calibration->padded) : std::nullopt);
    }
    // macro.refine.rounds: alternate a short GP burst (macros movable again, starting from the legalized, snapped
    // and collapsed pose) with the macro legalization hook (edge snap, dead-space collapse, track alignment). The
    // burst is a warm restart like the legroute area resume: the density weight of the previous solve, the final
    // wirelength smoothing, a small step, fillers seeded in the free space and the overflow held where it is. A
    // GpState continuation would resume the pre-legalization optimizer pose and discard the macro edits.
    const bool refine_macros
        = options.macro_refine_rounds > 0 && options.macro_refine_iterations > 0 && !live_session && !terminal_active && control.legalize
          && bool(control.after_macro_legalize)
          && std::any_of(v.design.node_macro.begin(), v.design.node_macro.begin() + v.design.num_movable, [](auto macro) { return macro != 0; });
    for (unsigned round = 0; refine_macros && round < options.macro_refine_rounds; ++round) {
      const auto before_x = v.design.node_x, before_y = v.design.node_y;
      auto burst = control;
      const int steps = static_cast<int>(options.macro_refine_iterations);
      burst.max_iterations = burst.schedule_iterations = burst.min_iterations = steps;
      burst.post_density_factor = 0;
      burst.hold_overflow = true;
      burst.fillers_in_whitespace = true;
      burst.wirelength_gamma_start = burst.wirelength_gamma_end;
      burst.max_step = std::min(burst.max_step, .05);
      if (metrics.density_weight > 0) {
        burst.density_weight_seed = metrics.density_weight;
      }
      burst.checkpoint = {};
      burst.before_legalize = {};
      // macro.anchor pulls belong to the main macro GP; a refine burst starts from the legal frame without them.
      burst.macro_pull_update = {};
      burst.macro_pull_interval = 0;
      burst.macro_density_margin = {};
      // A round whose macro legalization fails (e.g. no legal routing-track alignment) is dropped: the previous
      // round's legal frame stays and refinement stops.
      auto saved = v.design;
      const auto saved_snap = std::tuple{v.edge_snap_moved, v.edge_snap_moves, v.edge_snap_distance};
      const auto saved_pdn = std::pair{v.pdn_alignments, v.pdn_fallbacks};
      const auto saved_dead = v.dead_space_collapse;
      dp::Result again;
      try {
        if (macro_plan) {
          again = macro_plan->place(v.design, burst);
        } else if (!v.ware_macros.empty()) {
          again = place_ware_macros(v, burst, options).value();
        } else {
          again = dreamplace(v.design, burst);
        }
      } catch (const std::runtime_error& error) {
        v.design = std::move(saved);
        std::tie(v.edge_snap_moved, v.edge_snap_moves, v.edge_snap_distance) = saved_snap;
        std::tie(v.pdn_alignments, v.pdn_fallbacks) = saved_pdn;
        v.dead_space_collapse = saved_dead;
        View::Refine_round failed;
        failed.iterations = -1;
        v.refine_rounds.push_back(failed);
        std::fprintf(stderr, "macro refine round %u failed (%s); keeping the previous round\n", round + 1, error.what());
        break;
      }
      // A round is a local search step on the legal macro frame: keep it only when the legal, detailed-placed
      // wirelength improves. A burst that loses wirelength (macros dragged by a re-spread, a collapse that
      // stretches nets) is undone and refinement stops; the previous frame is already legal.
      if ((!control.macro_only_legalize && !again.legal) || again.hpwl >= metrics.hpwl) {
        std::fprintf(stderr, "macro refine round %u rejected: hpwl %.6g um (legal %d) does not improve %.6g um\n", round + 1, again.hpwl / tech.dbu,
                     int(again.legal), metrics.hpwl / tech.dbu);
        v.design = std::move(saved);
        std::tie(v.edge_snap_moved, v.edge_snap_moves, v.edge_snap_distance) = saved_snap;
        std::tie(v.pdn_alignments, v.pdn_fallbacks) = saved_pdn;
        v.dead_space_collapse = saved_dead;
        View::Refine_round rejected;
        rejected.iterations = again.iterations;
        rejected.hpwl = again.hpwl;
        rejected.overflow = again.overflow;
        rejected.rejected = true;
        v.refine_rounds.push_back(rejected);
        break;
      }
      metrics.legal = again.legal;
      metrics.hpwl = again.hpwl;
      View::Refine_round record;
      record.iterations = again.iterations;
      record.hpwl = again.hpwl;
      record.overflow = again.overflow;
      record.density_weight = again.density_weight;
      for (int i = 0; i < v.design.num_movable; ++i) {
        if (v.design.node_macro[i]) {
          const auto d = std::llround(std::abs(v.design.node_x[i] - before_x[i]) + std::abs(v.design.node_y[i] - before_y[i]));
          record.macro_displacement += d;
          record.moved_macros += d != 0;
        }
      }
      if (v.dead_space_collapse) {
        record.dead_area = v.dead_space_collapse->after.dead_area;
      }
      v.refine_rounds.push_back(record);
      std::fprintf(stderr, "macro refine round %u: %d GP steps, hpwl %.6g um, overflow %.4f, dead %.6g um2, %lld macros moved %.6g um\n", round + 1,
                   record.iterations, record.hpwl / tech.dbu, record.overflow, record.dead_area < 0 ? -1.0 : double(record.dead_area) / tech.dbu / tech.dbu,
                   static_cast<long long>(record.moved_macros), double(record.macro_displacement) / tech.dbu);
    }
    // macro.untangle: on the macro stage's legal frame, rounds of bus-ordered boundary pins on a regular grid of
    // square tiles (tile_rows placement rows on a side), the grid shifted by half a tile every other round so the next
    // cut lines fall inside the previous tiles. Each bus crossing a tile edge gets ordered virtual pins one cell apart
    // and the cells settle against them for a short GP; the macros keep their legal poses. Crossing wires untangle
    // before the final pass starts from these cells.
    if (options.macro_untangle_rounds > 0 && options.completed_stage == Placement_stage::macro && !terminal_active && v.design.num_movable > 0) {
      const auto t0 = std::chrono::steady_clock::now();
      const auto& layout = v.design.layout;
      const double tile = double(options.macro_untangle_tile_rows) * layout.row_height;
      std::vector<Bus_bit> identities;
      std::vector<std::string> drivers;
      for (const auto& [driver, sinks] : v.nets) {
        identities.push_back(physical_bus_bit(v, tech, driver, sinks));
        drivers.push_back(driver.instance == "PIN" ? driver.pin.str() : driver.instance + "/" + driver.pin);
      }
      const auto router = [](const std::vector<Busorder_point>& points) {
        const auto tree = steiner_tree(points);
        Busorder_tree segments;
        for (auto [a, b] : tree.edges) {
          segments.emplace_back(tree.points[a], tree.points[b]);
        }
        return segments;
      };
      Boundary_pin_options pin_options;
      pin_options.enabled = pin_options.split = pin_options.order = true;
      pin_options.iterations = options.macro_untangle_iterations;
      pin_options.max_displacement_um = kBoundaryDisplacementRows * layout.row_height / tech.dbu;
      double cell = 0;  // one cell apart: the widest flop
      for (const auto& c : v.cells) {
        const auto& m = tech.macros.at(c.macro);
        if (m.klass.starts_with("CORE") && std::ranges::any_of(m.pins, [](const auto& p) { return p.second.use == "CLOCK"; })) {
          cell = std::max(cell, m.width);
        }
      }
      pin_options.pitch_um = cell;
      std::vector<std::pair<double, double>> held;  // the legal macro poses
      for (int i = 0; i < v.design.num_movable; ++i) {
        held.emplace_back(v.design.node_x[i], v.design.node_y[i]);
      }
      const double before = dp::hpwl(v.design);
      unsigned done = 0;
      for (unsigned round = 0; tile > 0 && round < options.macro_untangle_rounds; ++round) {
        const double shift = round % 2 ? tile / 2 : 0;
        std::vector<Region_rect> rects;
        for (double y = layout.yl - shift; y < layout.yh; y += tile) {
          for (double x = layout.xl - shift; x < layout.xh; x += tile) {
            const Region_rect r{std::max(x, layout.xl), std::max(y, layout.yl), std::min(x + tile, layout.xh), std::min(y + tile, layout.yh)};
            if (r.xh - r.xl > layout.site_width && r.yh - r.yl > layout.row_height) {
              rects.push_back(r);
            }
          }
        }
        if (rects.size() < 2) {
          break;
        }
        const auto mesh = Region_mesh::from_rects(std::move(rects));
        // the macros are still movable nodes here (their poses are restored after the round), not boundary obstacles
        Boundary_pins pins(mesh, router, tech.dbu, pin_options, options.output_dir.empty() ? "" : std::format("{}/untangle/round{}", options.output_dir, round),
                           identities, {}, drivers);
        auto round_control = control;
        if (metrics.density_weight > 0) {
          round_control.density_weight_seed = metrics.density_weight;
        }
        pins.refine(v.design, round_control);
        for (int i = 0; i < v.design.num_movable; ++i) {
          if (v.design.node_macro[i]) {
            std::tie(v.design.node_x[i], v.design.node_y[i]) = held[i];
          }
        }
        ++done;
      }
      if (done && control.legalize && !live_session) {
        auto finish = control;
        finish.max_iterations = finish.min_slice_iterations = 0;
        const auto settled = dreamplace(v.design, finish);
        metrics.legal = settled.legal;
        metrics.hpwl = settled.hpwl;
      }
      std::fprintf(stderr, "macro untangle: %u rounds on %.4g um tiles, hpwl %.6g -> %.6g um (%.1f s)\n", done, tile / tech.dbu, before / tech.dbu,
                   dp::hpwl(v.design) / tech.dbu, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    }
#if defined(DREAMPLACE_NATIVE_PIN_TIMING_API) && DREAMPLACE_NATIVE_PIN_TIMING_API >= 2
    if (options.native_gp_timing && options.native_gp_timing->continuing_rollback) {
      std::ofstream report(options.output_dir + "/native_gp_transactions.json");
      report << std::format(R"({{"iterations":{},"selected_iteration":{},"rollback_history":[)", metrics.iterations, metrics.selected_iteration);
      bool first = true;
      for (const auto& event : metrics.rollback_history) {
        report << (first ? "" : ",") << std::format(R"({{"iteration":{},"restored_iteration":{}}})", event.iteration, event.restored_iteration);
        first = false;
      }
      report << "]}";
      if (!report) {
        throw std::runtime_error("cannot write native GP transaction report");
      }
    }
#endif
    anchor_final_override = nullptr;
    if (macro_anchor) {
      macro_anchor->finish(v.design, metrics.iterations);
    }
    if (refinement_active && (terminal_active || live_session)) {
      gp_density_weight = metrics.density_weight;
      refine_final_boundaries(v.design);
    }
    const auto sync_legal_pose = [&](const char* phase) {
      if (!v.partitioned()) {
        live_session->synchronize(v.design, control, session_identities(), phase);
        return;
      }
      // The optimizer may project a padded GP body even on a zero-step
      // rebind. Keep the independently packed physical sites authoritative.
      auto x = v.design.node_x, y = v.design.node_y;
      live_session->synchronize(v.design, control, session_identities(), phase);
      v.design.node_x.swap(x);
      v.design.node_y.swap(y);
    };
    if (live_session && !terminal_active && control.legalize) {
      auto finish = control;
      finish.max_iterations = finish.min_slice_iterations = 0;
      // Boundary refinement already ran with the retained session.
      const auto settled = dreamplace(v.design, finish);
      metrics.legal = settled.legal;
      metrics.hpwl = settled.hpwl;
      if (v.partitioned() && !provisional_cells) {
        // A session rebind clips origins to their GP boxes. If the native
        // rows spilled over a cut, first pack them onto distinct home sites.
        capture(v, tech, true);
        enforce_cell_chunks(v, tech, false, settled.legal);
      }
      sync_legal_pose("stage_legal_pose");
    }
    // The legroute plan rounds run after all ordinary GP/refinement, outside DREAMPlace hooks, on the physical
    // pins: the refinement's virtual region pins never constrain them. Late realization measures the anchored multi-row poses.
    if (terminal_active) {
      flow_trace::stage("global_router");  // the main placement is also the final one: no optimization follows it
    }
    if (terminal_active && options.legroute && (!multirow_cells || options.buffers_after_gr)) {
      run_plan_rounds(v.design);
    }
    if (live_session && !options.output_dir.empty()) {
      live_session->write(options.output_dir + "/placement_session.json");
    }
    if (terminal_active) {
      if (options.gui) {
        auto& d = v.design;
        gui::Stats stats;
        stats.iteration = metrics.iterations;
        stats.hpwl_um = gui_hpwl_um(d, d.node_x.data(), d.node_y.data(), tech.dbu);
        const auto map_environment = gui_map_environment(v, tech, options, control);
        const gui::Map_provider maps = [&](const std::string& kind, const gui::Frame& frame) {
          return gui_map(kind, d, frame.x.data(), frame.y.data(), frame.x.size(), *map_environment);
        };
        const auto timing = gui_timing_provider(&v, &tech, &options, &result, &d, d.node_x.data(), d.node_y.data(), d.node_x.size(), map_environment.get());
        const char* stage = options.route_handoff ? "route" : "legalize";
        if (options.route_handoff) {
          options.gui->begin_phase(gui_scene(v, tech, stage, options), d.node_x.data(), d.node_y.data(), d.node_x.size(), false);
        } else {
          options.gui->set_legalizer(gui_legalizer(v, tech, options));
        }
        auto edits = options.gui->gate(stage, d.node_x.data(), d.node_y.data(), d.node_x.size(), stats, &maps, &timing);
        if (!options.route_handoff) {
          gui_scoped_repair(edits, v, d, tech, options, result, *map_environment);
        }
        gui_apply_positions(d, edits);
      }
      if (options.snapshots && control.max_iterations == 0 && !zero_gp_snapshot_emitted && control.observer) {
        control.observer(v.design, dp::PlacementStage::global_placement, 0);
        zero_gp_snapshot_emitted = true;
      }
      // Geometric-only flows have no timed nets to protect. When a timer is
      // available, refresh it at the exact final GP coordinates before selection.
      if (control.checkpoint) {
        time_for_legalizer(v.design);
        write_legalize_timing("global_placement");
      }
      auto frame = sat_frame(v.design, false);
      // The two-row cells' row-access origin: the first core row before the
      // handoff taps cut rows under macros.
      const auto core_origins = multirow_cells ? first_core_rows(frame) : std::map<std::string, int64_t>{};
      if (options.handoff_taps) {
        const auto original_count = frame.components.size();
        add_handoff_taps(frame);
        handoff_cells.assign(frame.components.begin() + original_count, frame.components.end());
        handoff_rows = frame.rows;
      }
      auto terminal_options = terminal_controls(frame);
      // Anchor the two-row cells first; terminal legalization packs the
      // single-row cells around them as fixed obstacles, then they are released.
      if (multirow_cells) {
        multirow_report = anchor_frame(frame, anchor_controls(options, terminal_options, core_origins));
      }
      // A fixed core the optimized netlist fills close to its rows cannot hold every cell with its padding sites
      // (a 4-site gate then needs 6), while it can without them. The legalizer itself never relaxes its padding
      // (a refusal is atomic), so retry once without it and say so; a generated core grows instead (below).
      const auto legalize_fixed_frame = [&] {
        try {
          return terminal_legalize(tech, frame, final_gp_timing, terminal_options);
        } catch (const Terminal_legalize_unfit& e) {
          // With whole-color resynthesis on, the driver first tries to give area back (smaller bodies for the
          // colors that carry cones) and asks for the padding to go only after that.
          if ((options.allow_increase_area && options.generated_core) || terminal_options.padding_sites == 0 || options.terminal_unfit_keeps_padding) {
            throw;
          }
          livehd::diag::warn("pass.place", "terminal-padding-dropped", "unsupported")
              .msg(
                  "terminal legalization cannot fit the cells with {} padding site(s) per side ({}); legalizing without "
                  "padding",
                  terminal_options.padding_sites, e.what())
              .hint("the netlist fills the fixed core close to its row capacity; expect harder pin access")
              .emit();
          auto relaxed = terminal_options;
          relaxed.padding_sites = 0;
          return terminal_legalize(tech, frame, final_gp_timing, relaxed);
        }
      };
      if (options.route_handoff) {
        // The router gives the cells their sites: the wished positions go out as they are,
        // except tie cells, which go beside their loads (a tie left where it was seeded can be millimetres away).
        for (size_t i = 0; i < v.cells.size() && i < frame.components.size(); ++i) {
          v.cells[i].place = frame.components[i].place;  // the frame is the solved placement; the view follows it
        }
        localize_tie_sites(v, tech, options.technology().cells, options.preserve_imported_ties, true);
        for (size_t i = 0; i < v.cells.size() && i < frame.components.size(); ++i) {
          frame.components[i].place = v.cells[i].place;
        }
        if (options.clock_trunk_replant && options.restart_seed) {
          const auto r = replant_clock_trunk(v, frame, *options.restart_seed);
          for (size_t i = 0; i < v.cells.size() && i < frame.components.size(); ++i) {
            v.cells[i].place = frame.components[i].place;
          }
          std::fprintf(stderr, "pcrs trunk replant: %zu buffers moved, %.1f um total, %.1f um at most\n", r.moved, r.total_um, r.max_um);
        }
      } else {
        // The terminal legalizer legalizes (after the plan rounds with legroute). A generated core that may grow
        // restarts at a lower utilization when the cells do not fit (legalize_fixed_frame keeps its padding then);
        // a fixed core reports the failure.
        try {
          const flow_trace::Step legalize_step("legalize_cells");
          terminal_report = legalize_fixed_frame();
        } catch (const Terminal_legalize_unfit& e) {
          if (!options.allow_increase_area || !options.generated_core) {
            throw;
          }
          const double utilization = options.utilization * options.area_step;
          std::fprintf(stderr, "%s%s; placement restarts at utilization %.3f\n", options.legroute ? "legroute: " : "", e.what(), utilization);
          throw Placement_area_restart(utilization, std::min(options.density, utilization + .05));
        }
      }
      if (multirow_report) {
        release_multirow_anchors(frame, *multirow_report);
        adopt_rail_twins(v, frame);
        if (options.route_handoff) {
          for (const auto& anchor : multirow_report->anchors) {
            v.cells.at(anchor.component).place.status = frame.components.at(anchor.component).place.status;
          }
        }
      }
      std::optional<std::vector<ph::Component>> before_spread;
      if (options.tile_spread && !options.route_handoff) {
        // Abutting cells leave the detailed router no room for pin access: share each routing tile's whitespace.
        // Keep-outs the terminal legalizer honored: macro bodies with their halo and hard placement exclusions.
        std::vector<Spread_rect> keep_out;
        for (const auto& c : frame.components) {
          const auto m = tech.macros.find(c.macro);
          if (m != tech.macros.end() && ph::hard_macro(m->second) && c.place.is_valid()) {
            const auto margin = gcell::margin_for(v.macro_halos, c.name.view(), v.halo_x, v.halo_y);
            keep_out.push_back(margin.expand(Spread_rect{c.place.x, c.place.y, c.place.x + c.place.width, c.place.y + c.place.height}));
          }
        }
        for (const auto& e : ph::placement_exclusions(frame, frame.die)) {
          if (e.kind == ph::Placement_mask::hard) {
            keep_out.push_back({std::llround(e.rect.xl), std::llround(e.rect.yl), std::llround(e.rect.xh), std::llround(e.rect.yh)});
          }
        }
        std::vector<char> frozen;
        if (!terminal_options.domains.empty()) {
          frozen.assign(frame.components.size(), 0);
          for (size_t i = 0; i < frame.components.size() && i < terminal_options.domains.size(); ++i) {
            frozen[i] = terminal_options.domains[i].hold || terminal_options.domains[i].origins.has_value();
          }
        }
        before_spread = frame.components;
        const auto spread = spread_cells_in_tiles(tech, frame, 0, keep_out, frozen);
        std::fprintf(stderr, "tile spread: %lld cells moved (%lld pin-aligned), %.1f um total, routing tile %.2f um\n", static_cast<long long>(spread.moved),
                     static_cast<long long>(spread.aligned), double(spread.distance) / tech.dbu, double(spread.tile_w) / tech.dbu);
      }
      sat_install(v.design, frame);
      metrics.legal = options.route_handoff ? false : native_legal(v, tech, v.design);
      if (!metrics.legal && before_spread) {
        // A keep-out the spread does not model: keep the legalizer's pose rather than fail the run.
        std::string reason;
        dp::is_legal(v.design, &reason);
        std::fprintf(stderr, "tile spread: reverted, the spread pose is not legal (%s)\n", reason.c_str());
        frame.components = std::move(*before_spread);
        sat_install(v.design, frame);
        metrics.legal = native_legal(v, tech, v.design);
      }
      metrics.hpwl = dp::hpwl(v.design);
      metrics.alignment.cell_legalization_seconds = terminal_report ? terminal_report->seconds : 0;
      if (!metrics.legal && !options.route_handoff) {
        throw std::runtime_error("terminal legalization failed independent native geometry validation");
      }
      if (live_session) {
        install_planned_pose(v.design, frame);
        // The terminal packer can choose a different rectangle of a
        // stepped home. Rebind to that rectangle before synchronizing.
        fence_chunk_origins(v, false);
        sync_legal_pose("terminal_legal_pose");
        if (!options.output_dir.empty()) {
          live_session->write(options.output_dir + "/placement_session.json");
        }
      }
      if (terminal_report) {
        write_terminal_legalize_report(*terminal_report, frame, terminal_options, options.output_dir + "/terminal_legalize");
        // Written: only the run time and the accepted alignments are read after this. The per-cell and per-bin
        // records are a before/after copy of every cell.
        terminal_report->cells = {};
        terminal_report->bins = {};
      }
      if (options.handoff_taps) {
        std::ofstream report(options.output_dir + "/handoff_taps.json");
        report << std::format(
            R"({{"schema_version":1,"profile":"{}","rows":{},"fixed_components":{},"row_halo_um":{},"distance_um":{},"stage":"terminal_legalization","inner_block_cache":false}})",
            tech_profile->name, handoff_rows.size(), handoff_cells.size(), tech_profile->tap_row_halo, tech_profile->tap_distance)
               << '\n';
        if (!report) {
          throw std::runtime_error("cannot write handoff tap report");
        }
      }
      if (control.observer) {
        control.observer(v.design, dp::PlacementStage::legalization, metrics.iterations);
      }
    }
    if (final_timing && options.legalize_timing_strength > 0 && !options.satlegalize && !terminal_active && !options.route_handoff && !options.wished) {
      for (unsigned attempt = 0; attempt < options.legalize_timing_corrections; ++attempt) {
        const auto before = v.design;
        const auto before_metrics = metrics;
        const auto before_timing = final_gp_timing;
        auto correction = control;
        correction.max_iterations = correction.min_iterations = 8;
        correction.post_density_factor = 0;
        correction.checkpoint_interval = 0;
        bool accepted = false;
        try {
          auto trial = dreamplace(v.design, correction);
          accepted = trial.legal && timing_improves(before_timing, final_gp_timing) && final_gp_timing.violations <= before_timing.violations
                     && final_gp_timing.electrical_excess <= before_timing.electrical_excess + 1e-9;
          if (accepted) {
            metrics.hpwl = trial.hpwl;
            metrics.alignment.cell_legalization_seconds += trial.alignment.cell_legalization_seconds;
            metrics.detailed_placement_seconds += trial.detailed_placement_seconds;
          }
        } catch (const std::runtime_error&) {
        }
        std::ofstream report(options.output_dir + "/legalize_correction.jsonl", std::ios::app);
        report << std::format(R"({{"attempt":{},"iterations":8,"accepted":{}}})", attempt, accepted) << '\n';
        if (!accepted) {
          v.design = before;
          metrics = before_metrics;
          legal_timing_snapshot = true;
          macro_checkpoint_forced = true;
          control.checkpoint(v.design, control.max_iterations);
          legal_timing_snapshot = false;
          break;
        }
      }
    }
    if (sat_gp && sat_report && sat_retained) {
      const auto accepted = v.design;
      const auto accepted_metrics = metrics;
      const auto accepted_feedback = final_gp_timing;
      auto baseline = *sat_gp;
      auto fallback = control;
      fallback.max_iterations = 0;
      fallback.before_legalize = {};
      auto baseline_metrics = dreamplace(baseline, fallback);
      const auto baseline_feedback = final_gp_timing;
      const auto accepted_timing = [&](const Timing_feedback& after) {
        return after.violations <= baseline_feedback.violations && after.electrical_excess <= baseline_feedback.electrical_excess + 1e-9
               && (!baseline_feedback.wns || (after.wns && *after.wns >= *baseline_feedback.wns - 1e-9))
               && (!baseline_feedback.tns || (after.tns && *after.tns >= *baseline_feedback.tns - 1e-9))
               && ((!options.satlegalize_options.route_grid && options.satlegalize_options.region_width_um <= 0) || !baseline_feedback.hold_wns
                   || (after.hold_wns && *after.hold_wns >= *baseline_feedback.hold_wns - 1e-9));
      };
      bool route_accepted = true;
      if (sat_route_options) {
        auto scored_accepted = accepted, scored_baseline = baseline;
        // Hold timing weights fixed while comparing geometry, including demand
        // outside the SAT neighborhood. STA callbacks may refresh weights.
        scored_accepted.net_weights = scored_baseline.net_weights = sat_gp->net_weights;
        const auto a = dp::rudy(scored_accepted, *sat_route_options);
        const auto b = dp::rudy(scored_baseline, *sat_route_options);
        route_accepted
            = satlegalize_route_preserved({a.overflow, a.max_utilization, a.blocked_pins, a.unroutable_nets},
                                          {b.overflow, b.max_utilization, b.blocked_pins, b.unroutable_nets}, options.satlegalize_options.route_peak_floor);
        std::ofstream file(options.output_dir + "/sat_route_guard.json");
        file << std::format(
            R"({{"accepted":{},"peak_floor":{},"scope":"full post-legalization geometry with common pre-SAT weights","candidate":{{"overflow":{},"peak":{},"blocked_pins":{},"unroutable_nets":{}}},"baseline":{{"overflow":{},"peak":{},"blocked_pins":{},"unroutable_nets":{}}}}})",
            route_accepted, options.satlegalize_options.route_peak_floor, a.overflow, a.max_utilization, a.blocked_pins, a.unroutable_nets, b.overflow,
            b.max_utilization, b.blocked_pins, b.unroutable_nets)
             << '\n';
        if (!file) {
          throw std::runtime_error("cannot write SAT route guard");
        }
      }
      const bool alignments_preserved = satlegalize_preserved(tech, sat_frame(accepted, true), *sat_report);
      const bool timing_accepted = accepted_timing(accepted_feedback);
      if (options.snapshots) {
        // Keep both evaluated geometries even when the native guard rejects
        // the proposal. These are diagnostic poses, never accepted outputs.
        // A routing experiment must bind them to the pre-SAT topology and
        // audit masters, fixed geometry and IOs before constructing a DEF.
        const auto snapshot = [&](const dp::Design& design, bool legal, const char* name) {
          const auto frame = sat_frame(design, true);
          rapidjson::StringBuffer buffer;
          rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
          json.StartObject();
          json.Key("schema");
          json.Int(1);
          json.Key("scope");
          json.String("post-legalization SAT comparison; diagnostic poses, not accepted placement or topology");
          json.Key("legal");
          json.Bool(legal);
          json.Key("dbu_per_um");
          json.Int64(frame.dbu);
          json.Key("component_columns");
          json.StartArray();
          for (const char* column : {"name", "master", "x", "y", "orientation"}) {
            json.String(column);
          }
          json.EndArray();
          json.Key("components");
          json.StartArray();
          for (const auto& cell : frame.components) {
            json.StartArray();
            json.String(cell.name.c_str());
            json.String(cell.macro.c_str());
            json.Int64(cell.place.x);
            json.Int64(cell.place.y);
            json.String(ph::orientation_name(cell.place.orientation).c_str());
            json.EndArray();
          }
          json.EndArray();
          json.Key("terminal_columns");
          json.StartArray();
          for (const char* column : {"name", "x", "y", "orientation"}) {
            json.String(column);
          }
          json.EndArray();
          json.Key("terminals");
          json.StartArray();
          for (const auto& terminal : frame.terminals) {
            json.StartArray();
            json.String(terminal.name.c_str());
            json.Int64(terminal.x);
            json.Int64(terminal.y);
            json.String(ph::orientation_name(terminal.orientation).c_str());
            json.EndArray();
          }
          json.EndArray();
          json.EndObject();
          std::ofstream file(options.output_dir + "/" + name);
          file << buffer.GetString() << '\n';
          if (!file) {
            throw std::runtime_error("cannot write SAT comparison poses");
          }
        };
        snapshot(accepted, accepted_metrics.legal, "sat_proposal_positions.json");
        snapshot(baseline, baseline_metrics.legal, "sat_baseline_positions.json");
      }
      const auto feedback_json = [](const Timing_feedback& f) {
        const auto value = [](const auto& x) { return x ? std::format("{}", *x) : "null"; };
        return std::format(R"({{"wns":{},"tns":{},"hold_wns":{},"violations":{},"electrical_excess":{}}})", value(f.wns), value(f.tns), value(f.hold_wns),
                           f.violations, f.electrical_excess);
      };
      std::ofstream validation(options.output_dir + "/sat_validation.json");
      validation << std::format(R"({{"route_accepted":{},"alignments_preserved":{},"timing_accepted":{},"candidate":{},"baseline":{}}})", route_accepted,
                                alignments_preserved, timing_accepted, feedback_json(accepted_feedback), feedback_json(baseline_feedback))
                 << '\n';
      if (!validation) {
        throw std::runtime_error("cannot write SAT validation report");
      }
      if (route_accepted && alignments_preserved && timing_accepted) {
        v.design = accepted;
        metrics = accepted_metrics;
      } else {
        const size_t total = sat_report->accepted.size();
        sat_retained = 0;
        v.design = std::move(baseline);
        metrics = std::move(baseline_metrics);
        // The fixed-region experiment accepts the complete proposal or restores
        // the ordinary legal baseline. It does not retry smaller prefixes.
        // Legacy windows retain their existing bounded prefix relaxation.
        for (size_t prefix : {total / 2, (3 * total) / 4}) {
          if (options.satlegalize_options.region_width_um > 0 || options.satlegalize_options.route_grid) {
            break;
          }
          if (!prefix) {
            continue;
          }
          auto candidate = *sat_gp;
          auto frame = sat_frame(candidate, false);
          satlegalize_restore(frame, *sat_report, prefix);
          sat_install(candidate, frame);
          try {
            auto candidate_metrics = dreamplace(candidate, fallback);
            if (!satlegalize_preserved(tech, sat_frame(candidate, true), *sat_report, prefix) || !accepted_timing(final_gp_timing)) {
              continue;
            }
            v.design = std::move(candidate);
            metrics = std::move(candidate_metrics);
            sat_retained = prefix;
          } catch (const std::runtime_error&) {
          }
        }
      }
      // Rejected baseline/prefix analyses changed the persistent timer. Restore
      // it to the accepted graph/coordinates before further repair consumes it.
      legal_timing_snapshot = true;
      macro_checkpoint_forced = true;
      control.checkpoint(v.design, control.max_iterations);
      legal_timing_snapshot = false;
    }
    leave_macros();
    capture(v, tech, options.full && !provisional_cells);
  } else {
    leave_macros();
    metrics.legal = native_legal(v, tech, v.design);
    metrics.converged = false;
    capture(v, tech, options.full && !provisional_cells);
  }
  if (options.full && !options.timing_seed && !options.retain_placement && !options.analyze_colors_only && !terminal_active) {
    align_macro_geometry(v, tech, v.design, false, true);
    if (!defer_macro_cells) {
      localize_tie_sites(v, tech, options.technology().cells, options.preserve_imported_ties, provisional_cells);
    }
    metrics.legal = !provisional_cells && native_legal(v, tech, v.design);
    metrics.hpwl = dp::hpwl(v.design);
  }
  if (v.partitioned() && options.full && !options.timing_seed && !options.retain_placement && !options.analyze_colors_only
      && (!terminal_active || provisional_cells) && enforce_cell_chunks(v, tech, provisional_cells, metrics.legal)) {
    metrics.legal = !provisional_cells && native_legal(v, tech, v.design);
    metrics.hpwl = dp::hpwl(v.design);
  }
  if (boundary_pins) {
    for (const auto& sample : boundary_pins->samples()) {
      if (sample.stage == "after_gp") {
        metrics.overflow = sample.overflow;
        metrics.global_placement_seconds += sample.seconds;
      }
    }
    boundary_pins->observe(v.design, "after_legalization");
  }
  if (bus_order) {
    for (const auto& sample : bus_order->samples()) {
      if (sample.stage == "after_gp") {
        metrics.overflow = sample.overflow;
        metrics.global_placement_seconds += sample.seconds;
      }
    }
    bus_order->observe(v.design, "after_legalization");
  }
  if (sat_report) {
    auto final_frame = v.fp;
    final_frame.components.clear();
    for (const auto& c : v.cells) {
      final_frame.components.push_back({c.name, c.macro, c.place});
    }
    // Final tie relocation may exchange a functional user with a tie. Explicitly
    // relax any affected alignment rather than persisting an obsolete promise.
    if (sat_retained && !satlegalize_preserved(tech, final_frame, *sat_report, sat_retained)) {
      sat_retained = 0;
    }
    std::ofstream report(options.output_dir + "/satlegalize.json");
    const auto summary = std::format(
        R"({{"backend":"{}","encoding":"{}","windows":{},"trials":{},"accepted":{},"retained":{},"unknown":{},"conflicts":{},"oversized":{},"boundary_rejected":{},"hpwl_before":{},"hpwl_after":{},"seconds":{},"fallback":{}}})",
        options.satlegalize_options.backend, options.satlegalize_options.encoding, sat_report->windows, sat_report->trials, sat_report->accepted.size(),
        sat_retained, sat_report->unknown, sat_report->conflicts, sat_report->oversized, sat_report->boundary_rejected, sat_report->hpwl_before,
        sat_report->hpwl_after, sat_report->seconds, sat_retained == 0 ? "true" : "false");
    rapidjson::Document document;
    document.Parse(summary.c_str());
    sat_window_statistics(document, *sat_report, options.satlegalize_options, document.GetAllocator());
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
    document.Accept(writer);
    report << buffer.GetString() << '\n';
    if (!report) {
      throw std::runtime_error("cannot write satlegalize report");
    }
  }
  fs::create_directories(options.output_dir);
  if (options.fp_place) {
    fp_final = summarize_centroids(v.design);
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
    json.StartObject();
    json.Key("mode");
    json.String(options.iterations == 0 ? "fp-direct-macro-frame" : (options.fp_snap_enabled ? "fp-snap-frozen-targets" : "fp-unsnapped-frozen-targets"));
    json.Key("snap_enabled");
    json.Bool(options.fp_snap_enabled);
    json.Key("fixed_targets_enabled");
    json.Bool(options.iterations > 0 && options.fp_anchor > 0 && !fp_before.empty());
    json.Key("refinement_iterations");
    json.Int(metrics.iterations);
    json.Key("coordinate_units");
    json.String("DBU");
    json.Key("bins");
    json.Int(options.bins);
    json.Key("minimum_equivalent_cells");
    json.Double(options.fp_minimum);
    json.Key("color_candidates_enabled");
    json.Bool(v.color_centroids);
    json.Key("color_source");
    json.String(options.fp_color_source.c_str());
    json.Key("color_minimum_equivalent_cells");
    json.Double(v.color_minimum);
    json.Key("pin_adjust_enabled");
    json.Bool(options.fp_pin_adjust);
    json.Key("pin_interval");
    json.Int(options.fp_pin_interval);
    json.Key("pin_pitch_dbu");
    json.Double(io_pitch);
    json.Key("pin_updates");
    json.Uint64(fp_pin_history.size());
    json.Key("macro_pin_adjust_enabled");
    json.Bool(options.macro_pin_adjust);
    json.Key("macro_pin_updates");
    json.Uint64(macro_pin_history.size());
    json.Key("minimum_copies_per_parent");
    json.Int(options.fp_min_copies);
    json.Key("minimum_macros");
    json.Int(options.fp_min_macros);
    json.Key("copy_scope");
    json.String("immediate_hierarchy_parent");
    json.Key("target_density");
    json.Double(options.density);
    json.Key("attraction");
    json.Double(options.fp_attraction);
    json.Key("initial_repulsion_weight");
    json.Double(options.fp_repulsion);
    json.Key("fixed_anchor_macros_only");
    json.Bool(options.fp_anchor_macros_only);
    json.Key("fixed_anchor_weight");
    json.Double(options.fp_anchor);
    json.Key("distance_attraction");
    json.Bool(options.fp_distance_attraction);
    json.Key("attraction_outside");
    json.Double(options.fp_attraction_outside);
    json.Key("centroid_parent_weight");
    json.Double(options.fp_parent_weight);
    json.Key("centroid_parent_outside");
    json.Double(options.fp_parent_outside);
    json.Key("centroid_parent_seconds");
    json.Double(fp_metrics.centroid.parent_seconds);
    json.Key("macro_centroid_parent_seconds");
    json.Double(metrics.centroid.parent_seconds);
    json.Key("centroid_align_weight");
    json.Double(options.fp_align_weight);
    json.Key("centroid_align_sigma");
    json.Double(options.fp_align_sigma);
    json.Key("centroid_align_start");
    json.Int(options.fp_align_start);
    json.Key("centroid_align_full");
    json.Int(options.fp_align_full);
    json.Key("centroid_align_seconds");
    json.Double(fp_metrics.centroid.alignment_seconds);
    json.Key("macro_centroid_align_seconds");
    json.Double(metrics.centroid.alignment_seconds);
    json.Key("fp_attraction_coefficient");
    json.Double(fp_metrics.centroid.attraction_coefficient);
    json.Key("fp_attraction_calibration_iteration");
    json.Int(fp_metrics.centroid.attraction_calibration_iteration);
    json.Key("macro_attraction_coefficient");
    json.Double(metrics.centroid.attraction_coefficient);
    json.Key("macro_attraction_calibration_iteration");
    json.Int(metrics.centroid.attraction_calibration_iteration);
    json.Key("refinement_repulsion_weight");
    json.Double(control.centroid_repulsion_weight);
    json.Key("placement_cache_reused");
    json.Bool(false);
    json.Key("fp_iterations");
    json.Int(fp_metrics.iterations);
    json.Key("fp_virtual_filler_count");
    json.Int(fp_metrics.filler_count);
    json.Key("fp_virtual_filler_area_um2");
    json.Double(fp_metrics.filler_area / tech.dbu / tech.dbu);
    json.Key("fp_gp_seconds");
    json.Double(fp_metrics.global_placement_seconds);
    json.Key("fp_poisson_seconds");
    json.Double(fp_metrics.poisson_seconds);
    json.Key("fp_macro_cell_density_seconds");
    json.Double(fp_metrics.macro_cell_density_seconds);
    json.Key("fp_macro_cell_density_force");
    json.Double(fp_metrics.macro_cell_density_force);
    json.Key("fp_macro_density_pull_seconds");
    json.Double(fp_metrics.macro_density_pull_seconds);
    json.Key("fp_macro_density_pull_force");
    json.Double(fp_metrics.macro_density_pull_force);
    json.Key("fp_macro_density_pull_anchor_ratio");
    json.Double(fp_metrics.macro_density_pull_anchor_ratio);
    json.Key("fp_macro_routing_seconds");
    json.Double(fp_metrics.macro_routing_seconds);
    json.Key("fp_rudy_seconds");
    json.Double(fp_metrics.rudy_seconds);
    json.Key("fp_rudy_calls");
    json.Int(fp_metrics.rudy_calls);
    json.Key("fp_overflow");
    json.Double(fp_metrics.overflow);
    json.Key("fp_converged");
    json.Bool(fp_metrics.converged);
    json.Key("routability_macro_weight");
    json.Double(options.routability_macro_weight);
    json.Key("routability_macro_range");
    json.Double(options.routability_macro_range);
    json.Key("fp_routing_history");
    json.StartArray();
    for (const auto& sample : fp_metrics.history) {
      json.StartObject();
      json.Key("iteration");
      json.Int(sample.iteration);
      json.Key("route_peak_utilization");
      json.Double(sample.route_peak_utilization);
      json.Key("macro_routing_force");
      json.Double(sample.macro_routing_force);
      json.Key("macro_routing_channels");
      json.Uint64(sample.macro_routing_channels);
      json.EndObject();
    }
    json.EndArray();
    json.Key("fp_density_ready_iteration");
    json.Int(fp_metrics.density_iteration);
    json.Key("fp_continuation_iteration");
    json.Int(fp_metrics.continuation_deadline);
    json.Key("fp_continuation_limit");
    json.Bool(fp_metrics.continuation_limit);
    json.Key("fp_timing_observed");
    json.Bool(fp_metrics.timing_observed);
    json.Key("fp_timing_satisfied_at_last_checkpoint");
    json.Bool(fp_metrics.timing_satisfied);
    json.Key("timing_interval");
    json.Int(options.fp_timing_interval);
    json.Key("timing_min_weight");
    json.Double(options.timing_min_weight);
    json.Key("timing_spread_weight");
    json.Double(options.timing_spread_weight);
    json.Key("timing_max_weight");
    json.Double(options.timing_max_weight);
    json.Key("timing_margin");
    json.Double(options.timing_margin);
    json.Key("timing_exponent");
    json.Double(options.timing_exponent);
    json.Key("timing_pull");
    json.Double(options.timing_pull);
    json.Key("timing_smoothing");
    json.Double(options.timing_smoothing);
    json.Key("timing_max_updates");
    json.Int(options.fp_timing_max_updates);
    json.Key("initial_density_weight");
    json.Double(options.initial_density_weight);
    json.Key("timing_movement");
    json.Double(options.fp_timing_movement);
    json.Key("timing_after_density");
    json.Bool(options.fp_timing_after_density);
    json.Key("timing_stop_overflow");
    json.Double(control.stop_overflow);
    json.Key("timing_density_schedule");
    json.StartArray();
    for (const auto& sample : fp_metrics.checkpoint_history) {
      json.StartObject();
      json.Key("iteration");
      json.Int(sample.iteration);
      json.Key("overflow");
      json.Double(sample.overflow);
      json.Key("invoked");
      json.Bool(sample.invoked);
      json.Key("forced");
      json.Bool(sample.forced);
      json.EndObject();
    }
    json.EndArray();
    json.Key("timing_checkpoints");
    json.Uint(fp_checkpoints);
    json.Key("timing_sta_calls");
    json.Uint(fp_sta_calls);
    json.Key("timing_resized_cells");
    json.Uint(fp_resized);
    json.Key("timing_repair_edits");
    json.Uint(fp_repairs);
    json.Key("fp_max_circle_overlap");
    json.Double(fp_metrics.centroid.max_circle_overlap);
    json.Key("snap_feasible");
    if (options.fp_snap_enabled) {
      json.Bool(!fp_snap || fp_snap->feasible);
    } else {
      json.Null();
    }
    json.Key("snap_seconds");
    json.Double(fp_snap ? fp_snap->seconds : 0);
    json.Key("snap_rejected");
    json.Int(fp_snap ? fp_snap->rejected : 0);
    json.Key("snap_attempted");
    json.Int(fp_snap ? fp_snap->attempted : 0);
    json.Key("snap_infeasible_families");
    json.Int(fp_snap ? fp_snap->infeasible_families : 0);
    json.Key("snap_max_overlap");
    json.Double(fp_snap ? fp_snap->maximum_overlap : 0);
    json.Key("snap_max_boundary_violation_dbu");
    json.Double(fp_snap ? fp_snap->maximum_boundary_violation : 0);
    json.Key("snap_max_displacement");
    json.Double(fp_snap ? fp_snap->maximum_displacement : 0);
    json.Key("candidates");
    json.StartArray();
    for (size_t i = 0; i < fp_before.size(); ++i) {
      const auto &p = fp_before[i], &t = fp_snap->circles[i];
      json.StartObject();
      json.Key("name");
      json.String(p.name.c_str());
      json.Key("kind");
      json.String(i < v.hierarchy_centroids ? "hierarchy" : "color");
      json.Key("snap_eligible");
      json.Bool(i < v.hierarchy_centroids);
      json.Key("repulsion_scope");
      json.Int(v.design.centroid_groups[i].repulsion_scope);
      json.Key("family");
      json.Int(p.family);
      json.Key("parent");
      json.Int(p.parent);
      json.Key("copy_parent");
      json.String(v.design.centroid_groups[i].copy_parent.c_str());
      json.Key("copies_per_parent");
      json.Int(v.design.centroid_groups[i].copies_per_parent);
      json.Key("radius");
      json.Double(p.radius);
      json.Key("target_radius");
      json.Double(t.radius);
      json.Key("area");
      json.Double(p.area);
      json.Key("repulsion_area_dbu2");
      json.Double(v.design.centroid_groups[i].repulsion_area < 0 ? p.area : v.design.centroid_groups[i].repulsion_area);
      for (auto [key, x, y] : {
               std::tuple{       "before",              p.x,              p.y},
               std::tuple{       "target",              t.x,              t.y},
               std::tuple{"refinement_gp", centroid_gp[i].x, centroid_gp[i].y},
               std::tuple{        "legal",    fp_final[i].x,    fp_final[i].y}
      }) {
        json.Key(key);
        json.StartArray();
        json.Double(x);
        json.Double(y);
        json.EndArray();
      }
      json.EndObject();
    }
    json.EndArray();
    json.Key("relations");
    json.StartArray();
    if (fp_snap) {
      for (const auto& relation : fp_snap->relations) {
        json.StartObject();
        json.Key("kind");
        json.String(relation.kind.c_str());
        json.Key("axis");
        json.Int(relation.axis);
        json.Key("value");
        json.Double(relation.value);
        json.Key("nodes");
        json.StartArray();
        for (int n : relation.nodes) {
          json.Int(n);
        }
        json.EndArray();
        json.EndObject();
      }
    }
    json.EndArray();
    json.Key("fp_history");
    json.StartArray();
    for (const auto& s : fp_metrics.history) {
      json.StartObject();
      json.Key("route_model");
      json.String(dp::route_model_name(s.route_model));
      json.Key("route_probe");
      json.Bool(s.route_probe);
      json.Key("route_probe_overflow");
      json.Double(s.route_probe_overflow);
      json.Key("route_switch_rsmt");
      json.Double(s.route_switch_rsmt);
      json.Key("iteration");
      json.Int(s.iteration);
      json.Key("overflow");
      json.Double(s.overflow);
      json.Key("hpwl_dbu");
      json.Double(s.hpwl);
      json.Key("centroid_max_overlap");
      json.Double(s.centroid_max_overlap);
      json.Key("centroid_parent_edges");
      json.Uint64(s.centroid_parent_edges);
      json.Key("centroid_parent_max_distance");
      json.Double(s.centroid_parent_max_distance);
      json.Key("centroid_parent_force");
      json.Double(s.centroid_parent_force);
      json.Key("centroid_align_pairs");
      json.Uint64(s.centroid_align_pairs);
      json.Key("centroid_align_residual");
      json.Double(s.centroid_align_residual);
      json.Key("centroid_align_ramp");
      json.Double(s.centroid_align_ramp);
      json.Key("centroid_align_force");
      json.Double(s.centroid_align_force);
      json.EndObject();
    }
    json.EndArray();
    json.EndObject();
    std::ofstream out(options.output_dir + "/fp_place.json");
    if (!(out << buffer.GetString() << '\n')) {
      throw std::runtime_error("cannot write floorplan snap report");
    }
  }
  if (v.placement_colors) {
    const auto& colors = v.fp_coloring;
    std::vector<int> candidate(colors.colors.size(), -1);
    for (size_t g = v.hierarchy_centroids; g < v.design.centroid_groups.size(); ++g) {
      for (int c : v.design.centroid_groups[g].colors) {
        candidate[c] = g;
      }
    }
    std::vector<double> reserved(colors.colors.size());
    double physical = 0, uncolored = 0, unassigned = 0;
    std::ofstream membership(options.output_dir + "/fp_placement_colors.tsv");
    membership << "node\tcolor\tphysical_area_dbu2\treservation_recipients\n";
    for (size_t n = 0; n < v.cells.size(); ++n) {
      const double node_area = v.design.centroid_node_area[n];
      physical += node_area;
      std::vector<int> recipients;
      if (colors.owner[n] < 0) {
        uncolored += node_area;
        for (int c : colors.recipients[n]) {
          if (candidate[c] >= 0) {
            recipients.push_back(c);
          }
        }
        if (recipients.empty()) {
          unassigned += node_area;
        }
        for (int c : recipients) {
          reserved[c] += node_area / recipients.size();
        }
      }
      membership << v.cells[n].name << '\t' << colors.owner[n] << '\t' << node_area << '\t';
      for (size_t k = 0; k < recipients.size(); ++k) {
        membership << (k ? "," : "") << recipients[k];
      }
      membership << '\n';
    }
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
    json.StartObject();
    json.Key("source");
    json.String(options.fp_color_source.c_str());
    json.Key("hierarchy_scoped");
    json.Bool(true);
    json.Key("maximum_logic_equivalent_cells");
    json.Double(v.memory_colors ? v.color_maximum : 0);
    json.Key("initial_memory_groups");
    json.Int(colors.initial_memory_groups);
    json.Key("truncated_cones");
    json.Int(colors.truncated_cones);
    json.Key("merges_per_round");
    json.StartArray();
    for (int count : colors.merges_per_round) {
      json.Int(count);
    }
    json.EndArray();
    json.Key("physical_area_dbu2");
    json.Double(physical);
    json.Key("uncolored_area_dbu2");
    json.Double(uncolored);
    json.Key("reserved_area_dbu2");
    json.Double(uncolored - unassigned);
    json.Key("unassigned_area_dbu2");
    json.Double(unassigned);
    json.Key("equivalent_cell_area_dbu2");
    json.Double(dp::detail::centroid_cell_area(v.design));
    json.Key("minimum_equivalent_cells");
    json.Double(v.color_minimum);
    json.Key("membership_frozen_during_repair");
    json.Bool(v.frozen_centroids.has_value());
    json.Key("colors");
    json.StartArray();
    for (size_t c = 0; c < colors.colors.size(); ++c) {
      const auto& color = colors.colors[c];
      json.StartObject();
      json.Key("id");
      json.Uint64(c);
      json.Key("seed");
      json.String(color.name.c_str());
      json.Key("macros");
      json.Int(color.macros);
      json.Key("members");
      json.Uint64(color.members.size());
      json.Key("merged_seeds");
      json.Int(std::max(0, color.macros - 1));
      json.Key("candidate");
      json.Int(candidate[c]);
      json.Key("physical_area_dbu2");
      json.Double(color.area);
      json.Key("reserved_area_dbu2");
      json.Double(reserved[c]);
      json.Key("allocated_member_area_dbu2");
      json.Double(candidate[c] >= 0 ? v.design.centroid_groups[candidate[c]].repulsion_area - reserved[c] : 0);
      json.Key("repulsion_area_dbu2");
      json.Double(candidate[c] >= 0 ? v.design.centroid_groups[candidate[c]].repulsion_area : 0);
      json.EndObject();
    }
    json.EndArray();
    json.EndObject();
    std::ofstream out(options.output_dir + "/fp_placement_colors.json");
    if (!membership || !(out << buffer.GetString() << '\n')) {
      throw std::runtime_error("cannot write FP placement color report");
    }
  }
  if (v.centroids) {
    const auto final = summarize_centroids(v.design);
    const double equivalent_cell_area = dp::detail::centroid_cell_area(v.design);
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
    json.StartObject();
    json.Key("mode");
    json.String(options.iterations == 0 ? "fp-direct-macro-frame" : (options.fp_snap_enabled ? "fp-snap-frozen-targets" : "fp-unsnapped-frozen-targets"));
    json.Key("coordinate_units");
    json.String("DBU");
    json.Key("weight");
    json.Double(control.centroid_weight);
    json.Key("repulsion_weight");
    json.Double(control.centroid_repulsion_weight);
    json.Key("adaptive_repulsion");
    json.Bool(control.centroid_adaptive_repulsion);
    json.Key("circle_overlap_tolerance");
    json.Double(control.centroid_stop_overlap);
    json.Key("gp_circles_converged");
    json.Bool(metrics.centroid.circles_converged);
    json.Key("gp_circle_overlap_pairs");
    json.Uint64(metrics.centroid.circle_overlaps);
    json.Key("gp_max_circle_overlap");
    json.Double(metrics.centroid.max_circle_overlap);
    json.Key("effective_repulsion_weight");
    json.Double(metrics.centroid.effective_repulsion_weight);
    json.Key("target_density");
    json.Double(control.target_density);
    json.Key("equivalent_cell_area_dbu2");
    json.Double(equivalent_cell_area);
    json.Key("cache_reuse");
    json.Bool(cache.hit);
    json.Key("started");
    json.Bool(metrics.centroid.started);
    json.Key("completed");
    json.Bool(metrics.centroid.completed);
    json.Key("from_scratch");
    json.Bool(false);
    json.Key("start_iteration");
    json.Int(metrics.centroid.start_iteration);
    json.Key("iterations");
    json.Int(metrics.centroid.iterations);
    json.Key("force_seconds");
    json.Double(metrics.centroid.force_seconds);
    json.Key("minimum_equivalent_cells");
    json.Double(v.centroid_minimum);
    json.Key("minimum_copies_per_parent");
    json.Int(v.centroid_min_copies);
    json.Key("minimum_macros");
    json.Int(v.centroid_min_macros);
    json.Key("copy_scope");
    json.String("immediate_hierarchy_parent");
    json.Key("instances");
    json.StartArray();
    for (size_t i = 0; i < v.design.centroid_groups.size(); ++i) {
      const auto& g = v.design.centroid_groups[i];
      json.StartObject();
      json.Key("path");
      json.String(g.name.c_str());
      json.Key("kind");
      json.String(i < v.hierarchy_centroids ? "hierarchy" : "color");
      json.Key("snap_eligible");
      json.Bool(i < v.hierarchy_centroids);
      json.Key("repulsion_scope");
      json.Int(g.repulsion_scope);
      json.Key("copy_parent");
      json.String(g.copy_parent.c_str());
      json.Key("copies_per_parent");
      json.Int(g.copies_per_parent);
      json.Key("family");
      json.Int(g.family);
      json.Key("parent");
      json.Int(g.parent);
      json.Key("macros");
      json.Int(g.scope_macros);
      json.Key("scope_cells");
      json.Int(g.scope_cells);
      json.Key("anchor_cells");
      json.Int(final[i].cells);
      json.Key("anchor_macros");
      json.Int(final[i].macros);
      json.Key("anchor_area_dbu2");
      json.Double(final[i].area);
      json.Key("anchor_equivalent_cells");
      json.Double(final[i].area / equivalent_cell_area);
      json.Key("repulsion_radius_dbu");
      json.Double(std::sqrt((g.repulsion_area < 0 ? final[i].area : g.repulsion_area) / (std::acos(-1.) * control.target_density)));
      json.Key("repulsion_area_dbu2");
      json.Double(g.repulsion_area < 0 ? final[i].area : g.repulsion_area);
      json.Key("colors");
      json.StartArray();
      for (int c : g.colors) {
        json.Int(c);
      }
      json.EndArray();
      json.Key("equivalent_cells");
      json.Double(g.equivalent_cells);
      const auto write_sample = [&](const char* key, const std::vector<CentroidSample>& values) {
        json.Key(key);
        if (values.size() != v.design.centroid_groups.size()) {
          json.Null();
          return;
        }
        json.StartObject();
        json.Key("x");
        json.Double(values[i].x);
        json.Key("y");
        json.Double(values[i].y);
        json.Key("rms_radius");
        json.Double(values[i].radius);
        json.Key("parent_dx");
        json.Double(values[i].x - (g.parent < 0 ? (v.design.layout.xl + v.design.layout.xh) / 2 : values[g.parent].x));
        json.Key("parent_dy");
        json.Double(values[i].y - (g.parent < 0 ? (v.design.layout.yl + v.design.layout.yh) / 2 : values[g.parent].y));
        json.EndObject();
      };
      write_sample("initial", centroid_initial);
      write_sample("gp", centroid_gp);
      write_sample("final", final);
      json.EndObject();
    }
    json.EndArray();
    std::vector<int> anchors(v.design.centroid_color_names.size()), colored_cells(anchors.size()), colored_macros(anchors.size());
    for (const auto& g : v.design.centroid_groups) {
      for (int c : g.colors) {
        ++anchors[c];
      }
    }
    for (size_t n = 0; n < v.design.node_centroid_color.size(); ++n) {
      int c = v.design.node_centroid_color[n];
      if (c >= 0) {
        ++colored_cells[c];
        colored_macros[c] += v.design.node_macro[n] != 0;
      }
    }
    json.Key("colors");
    json.StartArray();
    for (size_t c = 0; c < anchors.size(); ++c) {
      json.StartObject();
      json.Key("id");
      json.Uint64(c);
      json.Key("key");
      json.String(v.design.centroid_color_names[c].c_str());
      json.Key("candidate_anchors");
      json.Int(anchors[c]);
      json.Key("cells");
      json.Int(colored_cells[c]);
      json.Key("macros");
      json.Int(colored_macros[c]);
      json.EndObject();
    }
    json.EndArray();
    json.EndObject();
    std::ofstream membership(options.output_dir + "/fp_membership.tsv");
    for (size_t n = 0; n < v.cells.size(); ++n) {
      membership << v.cells[n].name << '\t' << v.design.node_centroid_color[n] << '\n';
    }
    std::ofstream out(options.output_dir + "/fp_candidates.json");
    out << buffer.GetString() << '\n';
  }
  if (options.analyze_colors_only) {
    result.floorplan = v.fp;
    restore_imported_rows(result.floorplan, v);
    for (const auto& c : v.cells) {
      result.floorplan.components.push_back({c.name, c.macro, c.place});
    }
    result.qor = std::format(R"({{"schema_version":1,"kind":"floorplan_color_analysis","legal":false,"colors":{}}})", v.fp_coloring.colors.size());
    return result;
  }
  if (options.gui && !options.route_handoff && options.full && options.completed_stage == Placement_stage::final && !options.timing_seed
      && !options.retain_placement && !options.fp_place && !defer_macro_cells) {
    gui_edit_mode(v, tech, options, result, region_macros, region_ios);
  }
  // A restored or edited placement keeps the netlist's geometry template; the
  // rows each two-row cell landed on decide its PG rail stack.
  sync_rail_twins(v, tech, options);
  if (fixed_poses) {
    for (const auto& pose : *fixed_poses) {
      const auto it = v.cell.find(rebound_macro_names.at(pose.name));
      if (it == v.cell.end()) {
        throw std::runtime_error("placement lost saved macro: " + pose.name);
      }
      const auto& p = v.cells.at(it->second).place;
      if ((p.status != Status::FIXED && p.status != Status::LOCKED) || p.x != std::llround(pose.x_um * tech.dbu) || p.y != std::llround(pose.y_um * tech.dbu)
          || p.orientation != ph::parse_orientation(pose.orientation)) {
        throw std::runtime_error("placement did not retain the requested fixed macro pose: " + pose.name);
      }
    }
  }
  {
    gu::Placement_block::Writer blocks(&graph);
    for (auto& c : v.cells) {
      c.node.attr(attrs::place).set(c.place);
      blocks.set(c.node, c.block.view());
      v.fp.components.push_back({c.name, c.macro, c.place});
    }
    blocks.flush();
  }
  v.fp.components.insert(v.fp.components.end(), handoff_cells.begin(), handoff_cells.end());
  restore_imported_rows(v.fp, v);
  // Internal array order depends on which cells were cache-locked. Keep the
  // exported frame identical for the same physical placement.
  std::ranges::sort(v.fp.components, {}, &ph::Component::name);
  // Keep input port and net names identical: OpenROAD's structural Verilog
  // writer does not emit input aliases for otherwise valid DEF pin/net names.
  // Reserve every port name before choosing names for internal nets.
  std::set<std::string> net_names;
  for (auto& terminal : v.fp.terminals) {
    // Imported/staged aliases can name nets that are absent from the rebuilt
    // connectivity, especially unused inputs. Reconstruct every alias below.
    terminal.net.clear();
    net_names.insert(terminal.name);
  }
  for (size_t net = 0; net < v.drivers.size(); ++net) {
    const auto& driver = v.drivers[net];
    const auto& sinks = v.nets.at(driver);
    const auto name = handoff_net_name(v, driver, sinks, net, options.boundarypins.enabled, net_names);
    ph::Net n{name, {}};
    n.connections.push_back({driver.instance, driver.pin});
    for (const auto& sink : sinks) {
      n.connections.push_back({sink.instance, sink.pin});
    }
    for (const auto& c : n.connections) {
      if (c.instance == "PIN") {
        v.fp.terminals[v.terminal.at(c.pin)].net = name;
      }
    }
    v.fp.nets.push_back(std::move(n));
  }
  if (options.unresolved_def_nets && imported_frame) {
    restore_imported_source_nets(v.fp, *imported_frame);
  } else {
    append_cell_ties(v.fp, v, net_names);
  }
  // Unconnected input ports still need a DEF NET and stable terminal identity.
  for (auto& t : v.fp.terminals) {
    if (t.net.empty()) {
      t.net = t.name;
      v.fp.nets.push_back(terminal_net(v, t.net, t.name));
    }
  }
  // A macro-to-cell handoff freezes coordinates only for that solve. Do not
  // persist it as a user constraint into saved DEFs, graphs or cache frames.
  for (auto& terminal : v.fp.terminals) {
    if (const auto status = options.stage_pin_status.find(terminal.name); status != options.stage_pin_status.end()) {
      terminal.status = status->second;
    } else if (const auto saved = learned_pin_status.find(terminal.name); saved != learned_pin_status.end()) {
      terminal.status = saved->second;
    }
  }
  // Apply minimum metal rules throughout a routing handoff, including its macro
  // plan. A short track stub can end before the first usable via landing.
  shape_io_perimeter_pins(v.fp, options.buffers_after_gr || options.route_handoff ? &tech : nullptr);
  // The rows the placer used. The handoff rows below are cut under the macros: a view built on them would call every
  // macro's own footprint an excluded area, and refuse to move anything over it.
  const auto placement_rows = options.gui ? v.fp.rows : std::vector<ph::Row>{};
  const auto placement_blockages = options.gui ? v.fp.blockages : decltype(v.fp.blockages){};
  std::optional<ph::Floorplan> handoff_grid;
  Pg_channel_stats handoff_channel_stats;
  // Only a fresh final placement exports the physical handoff frame.
  const bool final_handoff
      = options.full && options.completed_stage == Placement_stage::final && !options.timing_seed && !options.retain_placement && !options.fp_place;
  // FP bus/pin adjustment chooses perimeter positions but leaves the seed layer and
  // shape. Before handing unpowered placement to a router, put those movable IOs
  // on the preferred edge layers with legal track, metal area and spacing.
  // Placement masks lie between the cells and the IOs. In both handoffs
  // the RC estimator reads the suffix starting at terminal_begin.
  if (!pg_profile && final_handoff && !options.optimization_pending && prepare_handoff_pins(tech, v.fp, options)) {
    for (size_t i = 0; i < v.fp.terminals.size(); ++i) {
      v.design.node_x.at(v.terminal_begin + i) = v.fp.terminals[i].x;
      v.design.node_y.at(v.terminal_begin + i) = v.fp.terminals[i].y;
    }
  }
  // The power grid is exported by the terminal pass alone: an optimization-pending call is followed by
  // finalize_placement, which builds the frame (a second export would find the grid already in it).
  if (pg_profile && final_handoff && !options.optimization_pending) {
    if (!handoff_rows.empty()) {
      v.fp.rows = handoff_rows;
    }
    handoff_grid = worker_supply ? apply_chunk_grid(tech, *worker_supply, v.fp, *pg_profile) : make_power_grid(tech, v.fp, *pg_profile, &handoff_channel_stats);
    handoff_grid->terminals = options.io_layers.empty() ? handoff_pins(tech, *handoff_grid, tech_profile->io_pin_layers[0], tech_profile->io_pin_layers[1])
                                                        : handoff_pins(tech, *handoff_grid, options.io_layer_names(tech));
    // Power terminals are appended only to the exported frame. The placement
    // and RC arrays continue to contain the original signal IO suffix.
    for (size_t i = 0; i < v.fp.terminals.size(); ++i) {
      if (v.fp.terminals[i].name != handoff_grid->terminals.at(i).name) {
        throw std::runtime_error("power-grid generation reordered signal IOs");
      }
      v.fp.terminals[i] = handoff_grid->terminals[i];
      v.design.node_x.at(v.terminal_begin + i) = v.fp.terminals[i].x;
      v.design.node_y.at(v.terminal_begin + i) = v.fp.terminals[i].y;
    }
  }
  for (const auto& t : v.fp.terminals) {
    Ann_place p;
    p.x = t.x;
    p.y = t.y;
    p.orientation = t.orientation;
    p.status = t.status;
    auto pin = top_pins.at(t.name);
    if (result.fp_library) {
      const auto name = std::string(pin.get_pin_name());
      pin = pin.get_master_node().is_input_node() ? result.graph->get_input_pin(name) : result.graph->get_output_pin(name);
    }
    const auto decl_name = std::string(pin.get_pin_name());
    if (result.graph->get_io()->get_bits(decl_name) <= 1) {
      pin.attr(attrs::pin_place).set(p);
    }
  }
  if (!handoff_rows.empty()) {
    v.fp.rows = handoff_rows;
  }
  if (options.full && !options.timing_seed && !options.retain_placement) {
    if (v.partitioned()) {
      const auto regions = chunk_regions(v, *v.chunk_homes, v.fp);
      for (size_t i = 0; i < v.fp.components.size(); ++i) {
        const auto& c = v.fp.components[i];
        if (!inside_chunk(regions[i], c.place)) {
          const auto& p = c.place;
          throw std::runtime_error(
              std::format("placement outside assigned chunk: {} footprint [{},{}..{},{}]", c.name.view(), p.x, p.y, p.x + p.width, p.y + p.height));
        }
      }
    }
    if (provisional_cells) {
      // The cells have no sites yet (the router gives them, or the final solve's legalization): macros and fixed
      // cells are the legal part.
      check_fixed_and_macro_legality(tech, v.fp, options);
    } else {
      check_legality(tech, v.fp, options);
    }
  }
  if (!missing_wire_rc && (!probe_cells || options.arrangement_search_evaluate)) {  // a trial that nobody times needs no wires
    result.parasitics = estimate_rc(v, tech, options, probe_cells ? nullptr : &result.pin_locations);
  }
  if (native_session && options.native_gp_timing->legal_output_guard) {
    // This follows actual final-frame legality and fresh final RC construction.
    // The independently frozen legal baseline is never replaced by GP timing.
    const auto acceptance = native_session->check_legal_output(*result.parasitics, true);
    write_legal_acceptance(acceptance, true, true);
    if (!acceptance.passed()) {
      throw std::invalid_argument("native final legal timing rejected output: " + acceptance.reason);
    }
  }
  if (result.parasitics) {
    record_poses(*result.parasitics, v);
  }
  if (result.parasitics && !options.has_physical_clock_tree()) {
    // Classification is only needed to attach the cuts. Release its pin sets
    // before allocating the persisted RC text.
    const auto persisted_controls = prects_networks(tech, v.fp, v.prects);
    for (const auto& net : result.parasitics->nets) {
      if (persisted_controls.timing_cuts.contains(net.driver)) {
        result.parasitics->timing_cuts.insert(net.driver);
      }
    }
  }
  if (probe_cells) {
    // Placement, legality and timing cuts are now complete. A learning
    // snapshot never publishes DEF, metadata, cache entries or graphs.
    result.prects = v.prects;
    result.accepted_chunk_plan = v.chunk_plan;
    result.floorplan = std::move(v.fp);
    result.gp_bins = metrics.bins_x;
    result.gp_fillers = metrics.filler_count > 0;
    std::ranges::fill(v.design.net_weights, 1.);
    result.qor = std::format(R"({{"hpwl_um":{},"gp_overflow":{}}})", dp::hpwl(v.design) / tech.dbu, metrics.overflow);
    return result;
  }
  fs::create_directories(options.output_dir);
  {
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
    json.StartObject();
    json.Key("schema_version");
    json.Int(1);
    json.Key("global_model");
    json.String(options.route_model.c_str());
    json.Key("degree");
    json.Int(options.route_degree);
    json.Key("accuracy");
    json.Int(options.route_accuracy);
    json.Key("routability");
    json.Bool(options.routability);
    json.Key("stages");
    json.StartObject();
    for (const auto& [name, stage] : {
             std::pair{   "fp",    &options.fp_route},
             std::pair{"macro", &options.macro_route},
             std::pair{"final", &options.final_route}
    }) {
      const auto policy = route_policy(options, *stage);
      json.Key(name);
      json.StartObject();
      json.Key("requested_model");
      json.String(stage->model.c_str());
      json.Key("model");
      json.String(dp::route_model_name(policy.model));
      json.Key("feedback_enabled");
      const bool feedback = stage == &options.macro_route && options.macro_mode == "h2d" ? options.macro_parameters.routability : options.routability;
      json.Bool(feedback && policy.model != dp::RouteModel::off);
      json.Key("switch");
      json.Double(policy.switch_overflow);
      json.Key("target");
      json.Double(policy.target_overflow);
      json.Key("hold");
      json.Int(policy.hold);
      json.Key("probe");
      json.Bool(policy.probe);
      json.Key("probe_iterations");
      json.Int(policy.probe_iterations);
      json.Key("probe_model");  // the convergence probe always measures RSMT
      json.String(dp::route_model_name(dp::RouteModel::rsmt));
      json.EndObject();
    }
    json.EndObject();
    json.EndObject();
    std::ofstream resolved(options.output_dir + "/route_options.json");
    resolved << buffer.GetString() << '\n';
    if (!resolved) {
      throw std::runtime_error("cannot write resolved route options");
    }
  }
  if (!metrics.history.empty() || !metrics.detailed_history.empty()) {
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
    json.StartObject();
    json.Key("bins_x");
    json.Int(metrics.bins_x);
    json.Key("route_model");
    json.String(dp::route_model_name(metrics.route_model));
    json.Key("route_never_switched");
    json.Bool(control.route.model == dp::RouteModel::automatic && metrics.route_switch_iteration < 0);
    json.Key("route_switch_iteration");
    json.Int(metrics.route_switch_iteration);
    json.Key("route_probe_overflow");
    json.Double(metrics.route_probe_overflow);
    json.Key("route_switch_rudy");
    json.Double(metrics.route_switch_rudy);
    json.Key("route_switch_rsmt");
    json.Double(metrics.route_switch_rsmt);
    json.Key("route_switch");
    json.Double(control.route.switch_overflow);
    json.Key("route_target");
    json.Double(control.route.target_overflow);
    json.Key("route_hold");
    json.Int(control.route.hold);
    json.Key("route_degree");
    json.Int(control.route.degree);
    json.Key("route_accuracy");
    json.Int(control.route.accuracy);

    json.Key("routability_macro_weight");
    json.Double(options.routability_macro_weight);
    json.Key("routability_macro_range");
    json.Double(options.routability_macro_range);
    json.Key("macro_routing_seconds");
    json.Double(metrics.macro_routing_seconds);
    json.Key("magnet_seconds");
    json.Double(metrics.magnet_seconds);
    json.Key("local_density_seconds");
    json.Double(metrics.local_density_seconds);
    json.Key("macro_fill_cell_space");
    json.Bool(control.filler_cell_space);
    json.Key("macro_filler_fraction");
    json.Double(control.filler_macro_fraction);
    json.Key("virtual_fillers");
    json.Bool(options.virtual_fillers);
    json.Key("virtual_filler_count");
    json.Int(metrics.filler_count);
    json.Key("virtual_filler_area_um2");
    json.Double(metrics.filler_area / tech.dbu / tech.dbu);
    json.Key("local_density_force");
    json.Double(metrics.local_density_force);
    json.Key("local_density_weight");
    json.Double(control.local_density_weight);
    json.Key("local_density_target");
    json.Double(control.local_density_target < 0 ? control.target_density : control.local_density_target);
    json.Key("timing_spread_weight");
    json.Double(control.timing_spread_weight);
    json.Key("timing_spread_cells");
    json.Int(metrics.timing_spread_cells);
    json.Key("timing_spread_min_mobility");
    json.Double(metrics.timing_spread_min_mobility);
    json.Key("macro_cell_density_weight");
    json.Double(control.macro_cell_density_weight);
    json.Key("macro_cell_density_reach");
    json.Double(control.macro_cell_density_reach);
    json.Key("macro_cell_density_screening_length_dbu");
    json.Double(metrics.macro_cell_density_screening_length);
    json.Key("macro_cell_density_coefficient");
    json.Double(metrics.macro_cell_density_coefficient);
    json.Key("macro_cell_density_seconds");
    json.Double(metrics.macro_cell_density_seconds);
    json.Key("macro_cell_density_force");
    json.Double(metrics.macro_cell_density_force);
    json.Key("local_density_grid_seconds");
    json.Double(metrics.local_density_grid_seconds);
    json.Key("macro_density_pull_weight");
    json.Double(control.macro_density_pull_weight);
    json.Key("macro_density_pull_seconds");
    json.Double(metrics.macro_density_pull_seconds);
    json.Key("macro_density_pull_force");
    json.Double(metrics.macro_density_pull_force);
    json.Key("macro_density_pull_anchor_ratio");
    json.Double(metrics.macro_density_pull_anchor_ratio);
    json.Key("local_density_bins");
    json.Int(options.local_density_bins);
    json.Key("dynamic_bins");
    json.Bool(options.dynamic_bins);
    json.Key("rudy_seconds");
    json.Double(metrics.rudy_seconds);
    json.Key("rudy_calls");
    json.Int(metrics.rudy_calls);
    json.Key("bins_y");
    json.Int(metrics.bins_y);
    json.Key("stop_overflow");
    json.Double(control.stop_overflow);
    json.Key("initial_density_weight");
    json.Double(control.density_weight_seed.value_or(control.initial_density_weight));
    json.Key("density_weight_seeded");
    json.Bool(control.density_weight_seed.has_value());
    json.Key("poisson_seconds");
    json.Double(metrics.poisson_seconds);
    json.Key("global_placement_seconds");
    json.Double(metrics.global_placement_seconds);
    json.Key("macro_legalization_seconds");
    json.Double(metrics.alignment.macro_legalization_seconds);
    json.Key("cell_legalization_seconds");
    json.Double(metrics.alignment.cell_legalization_seconds);
    json.Key("detailed_placement_seconds");
    json.Double(metrics.detailed_placement_seconds);
    json.Key("detailed_kernels");
    json.StartArray();
    for (const auto& sample : metrics.detailed_history) {
      json.StartObject();
      json.Key("kernel");
      json.String(sample.kernel.c_str());
      json.Key("weighted_hpwl_before");
      json.Double(sample.before);
      json.Key("weighted_hpwl_after");
      json.Double(sample.after);
      json.Key("legal");
      json.Bool(sample.legal);
      json.Key("legality_issue");
      json.String(sample.legality_issue.c_str());
      json.Key("macros_preserved");
      json.Bool(sample.macros_preserved);
      json.Key("accepted");
      json.Bool(sample.accepted);
      json.EndObject();
    }
    json.EndArray();
    json.Key("converged");
    json.Bool(metrics.converged);
    json.Key("density_ready_iteration");
    json.Int(metrics.density_iteration);
    json.Key("continuation_iteration");
    json.Int(metrics.continuation_deadline);
    json.Key("continuation_limit");
    json.Bool(metrics.continuation_limit);
    json.Key("density_stalled");
    json.Bool(metrics.density_stalled);
    json.Key("overflow_floor");
    json.Double(metrics.overflow_floor);
    json.Key("target_density");
    json.Double(control.target_density);
    json.Key("route_stalled");
    json.Bool(metrics.route_stalled);
    json.Key("post_density_plateau");
    json.Bool(metrics.post_density_plateau);
    json.Key("post_density_best_iteration");
    json.Int(metrics.post_density_best_iteration);
    json.Key("objective_converged");
    json.Bool(metrics.objective_converged);
    json.Key("timing_observed_in_gp");
    json.Bool(metrics.timing_observed);
    json.Key("timing_satisfied_at_last_checkpoint");
    json.Bool(metrics.timing_satisfied);
    json.Key("iterations");
    json.Int(metrics.iterations);
    json.Key("selected_iteration");
    json.Int(metrics.selected_iteration);
    json.Key("samples");
    json.StartArray();
    for (const auto& s : metrics.history) {
      json.StartObject();
      json.Key("iteration");
      json.Int(s.iteration);
      json.Key("overflow");
      json.Double(s.overflow);
      json.Key("hpwl_dbu");
      json.Double(s.hpwl);
      json.Key("raw_overflow");
      json.Double(s.raw_overflow);
      json.Key("overflow_floor");
      json.Double(s.overflow_floor);
      json.Key("density_weight");
      json.Double(s.density_weight);
      json.Key("route_overflow");
      json.Double(s.route_overflow);
      json.Key("route_model");
      json.String(dp::route_model_name(s.route_model));
      json.Key("route_sampled");
      json.Bool(s.route_sampled);
      json.Key("route_seconds");
      json.Double(s.route_seconds);
      json.Key("route_bins");
      json.Int(s.route_bins);
      json.Key("route_switch_iteration");
      json.Int(s.route_switch_iteration);
      json.Key("route_probe_overflow");
      json.Double(s.route_probe_overflow);
      json.Key("route_switch_rudy");
      json.Double(s.route_switch_rudy);
      json.Key("route_switch_rsmt");
      json.Double(s.route_switch_rsmt);
      json.Key("route_probe");
      json.Bool(s.route_probe);
      json.Key("route_blocked_pins");
      json.Int(s.route_blocked_pins);
      json.Key("route_unroutable_nets");
      json.Int(s.route_unroutable_nets);
      json.Key("route_calls");
      json.Int(s.route_calls);
      json.Key("route_rudy_seconds");
      json.Double(s.route_rudy_seconds);
      json.Key("route_rsmt_seconds");
      json.Double(s.route_rsmt_seconds);

      json.Key("route_peak_utilization");
      json.Double(s.route_peak_utilization);
      json.Key("macro_routing_force");
      json.Double(s.macro_routing_force);
      json.Key("macro_routing_channels");
      json.Uint64(s.macro_routing_channels);
      json.Key("inflation_area_ratio");
      json.Double(s.inflation_area_ratio);
      json.Key("model_density");
      json.Double(s.model_density);
      json.Key("filler_charge_scale");
      json.Double(s.filler_charge_scale);
      json.Key("macro_opacity");
      json.Double(s.macro_opacity);
      json.Key("macro_exclusion_scale");
      json.Double(s.macro_exclusion_scale);
      json.Key("local_density_weight");
      json.Double(s.local_density_weight);
      json.Key("macro_overlap_pairs");
      json.Uint64(s.macro_overlaps);
      json.Key("macro_stack_pairs");
      json.Uint64(s.macro_stacks);
      json.Key("align_pairs");
      json.Uint64(s.align_pairs);
      json.Key("align_residual");
      json.Double(s.align_residual);
      json.Key("align_ramp");
      json.Double(s.align_ramp);
      json.Key("align_force");
      json.Double(s.align_force);
      json.Key("magnet_round");
      json.Int(s.magnet_round);
      json.Key("magnet_groups");
      json.Int(s.magnet_groups);
      json.Key("macro_move_max");
      json.Double(s.macro_move_max);
      json.Key("macro_move_rms");
      json.Double(s.macro_move_rms);
      json.Key("last_instability_iteration");
      json.Int(s.last_instability_iteration);
      if (control.centroid_adaptive_repulsion) {
        json.Key("centroid_overlap_pairs");
        json.Uint64(s.centroid_overlaps);
        json.Key("centroid_max_overlap");
        json.Double(s.centroid_max_overlap);
        json.Key("centroid_repulsion_weight");
        json.Double(s.centroid_repulsion_weight);
      }
      json.EndObject();
    }
    json.EndArray();
    json.EndObject();
    std::ofstream output(options.output_dir + "/gp_history.json");
    if (!(output << buffer.GetString() << '\n')) {
      throw std::runtime_error("cannot write GP history");
    }
    if (!metrics.converged) {
      if (control.centroid_adaptive_repulsion) {
        std::print(stderr, "WARNING: centroid-circle maximum relative overlap {:.6f} (target {:.6f}); effective penalty {:.1f}\n",
                   metrics.centroid.max_circle_overlap, control.centroid_stop_overlap, metrics.centroid.effective_repulsion_weight);
      }
      std::print(stderr,
                 "WARNING: native DREAMPlace GP stopped at {} iterations ({}) with overflow {:.6f} (target {:.6f}, floor {:.6f}); "
                 "objective settled {}, timing observed {}, last timing satisfied {}\n",
                 metrics.iterations,
                 metrics.density_stalled && metrics.overflow_floor > control.stop_overflow ? "density infeasible; handing off to legalization"
                 : metrics.density_stalled                                                 ? "density stalled"
                 : metrics.route_stalled                                                   ? "routing stalled; handing off to legalization"
                 : metrics.post_density_plateau                                            ? "post-density plateau; drifted iterate replaced"
                 : metrics.continuation_limit                                              ? "post-density budget"
                                                                                           : "iteration cap",
                 metrics.overflow, control.stop_overflow, metrics.overflow_floor, metrics.objective_converged, metrics.timing_observed,
                 metrics.timing_satisfied);
    }
  }
  if (v.align_macros && !options.output_dir.empty()) {
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
    json.StartObject();
    json.Key("coordinate_units");
    json.String("microns");
    json.Key("weight");
    json.Double(options.macro_align_weight);
    json.Key("global_same_master");
    json.Bool(options.macro_align_global);
    json.Key("gp_alignment_seconds");
    json.Double(metrics.macro_alignment_seconds);
    json.Key("sigma");
    json.Double(options.macro_align_sigma);
    json.Key("start");
    json.Int(options.macro_align_start);
    json.Key("full");
    json.Int(options.macro_align_full);
    json.Key("snap");
    json.Bool(options.macro_snap);
    json.Key("snap_tolerance");
    json.Double(options.macro_snap_tolerance);
    json.Key("snap_weight");
    json.Int(options.macro_snap_weight);
    json.Key("snap_mode");
    json.String(options.macro_snap_mode.c_str());
    const auto& a = metrics.alignment;
    const auto macro_name = [&](int i) {
      const auto found = v.ware_macros.find(i);
      return found == v.ware_macros.end() ? v.cells.at(i).name.c_str() : found->second.name.c_str();
    };
    if (!v.ware_macros.empty()) {
      json.Key("temporary_ware_macros");
      json.StartArray();
      for (const auto& [i, block] : v.ware_macros) {
        json.StartObject();
        json.Key("name");
        json.String(block.name.c_str());
        json.Key("class");
        json.Int(block.align_class);
        json.Key("snap_class");
        json.Int(block.snap_class);
        json.Key("x");
        json.Double(v.design.node_x[i] / tech.dbu);
        json.Key("y");
        json.Double(v.design.node_y[i] / tech.dbu);
        json.Key("width");
        json.Double(block.width / tech.dbu);
        json.Key("height");
        json.Double(block.height / tech.dbu);
        json.Key("halo");
        json.Double(0);
        json.EndObject();
      }
      json.EndArray();
    }
    json.Key("regularity_attempted");
    json.Int(a.regularity.attempted);
    json.Key("regularity_rejected");
    json.Int(a.regularity.rejected);
    json.Key("regularity_infeasible_classes");
    json.Int(a.regularity.infeasible_families);
    json.Key("regularity_seconds");
    json.Double(a.regularity.seconds);
    json.Key("snap_classes");
    json.StartArray();
    if (v.hierarchy_snap) {
      for (size_t n = 0; n < v.cells.size(); ++n) {
        if (v.design.node_snap_class[n] < 0) {
          continue;
        }
        json.StartObject();
        json.Key("node");
        json.String(v.cells[n].name.c_str());
        json.Key("master");
        json.String(v.cells[n].macro.c_str());
        json.Key("class");
        json.Int(v.design.node_snap_class[n]);
        json.EndObject();
      }
    }
    json.EndArray();
    json.Key("regularity_relations");
    json.StartArray();
    for (const auto& relation : a.regularity.relations) {
      json.StartObject();
      json.Key("kind");
      json.String(relation.kind.c_str());
      json.Key("axis");
      json.Int(relation.axis);
      json.Key("nodes");
      json.StartArray();
      for (int c : relation.nodes) {
        int n = std::stoi(a.regularity.circles.at(c).name);
        json.String(macro_name(n));
      }
      json.EndArray();
      json.EndObject();
    }
    json.EndArray();
    json.Key("soft_constraints");
    json.StartArray();
    for (const auto& constraint : a.constraints) {
      json.StartArray();
      json.String(macro_name(constraint.a));
      json.String(macro_name(constraint.b));
      json.Int(constraint.axis);
      json.Double(constraint.offset / tech.dbu);
      json.EndArray();
    }
    json.EndArray();
    json.Key("macro_legalization_s");
    json.Double(a.macro_legalization_seconds);
    json.Key("cell_legalization_s");
    json.Double(a.cell_legalization_seconds);
    json.Key("groups_x");
    json.Uint64(a.x_groups);
    json.Key("groups_y");
    json.Uint64(a.y_groups);
    json.Key("members");
    json.Uint64(a.members);
    json.Key("members_both_axes");
    json.Uint64(a.both_axes);
    json.Key("exact_groups");
    json.Uint64(a.exact_groups);
    json.Key("broken_groups");
    json.Uint64(a.broken_groups);
    json.Key("violated_soft_arcs_after_site_rounding");
    json.Uint64(a.soft_violations);
    auto displacement = a.macro_displacements;
    std::sort(displacement.begin(), displacement.end());
    json.Key("macro_displacement_median_um");
    json.Double(displacement.empty() ? 0 : displacement[(displacement.size() - 1) / 2] / tech.dbu);
    json.Key("macro_displacement_max_um");
    json.Double(displacement.empty() ? 0 : displacement.back() / tech.dbu);
    json.Key("macro_displacement_above100um");
    json.Uint64(std::count_if(displacement.begin(), displacement.end(), [&](double x) { return x > 100 * tech.dbu; }));
    json.Key("groups");
    json.StartArray();
    for (const auto& group : a.groups) {
      json.StartObject();
      json.Key("class");
      json.Int(group.align_class);
      json.Key("axis");
      json.String(group.axis == dp::Axis::x ? "x" : "y");
      json.Key("padded_target_um");
      json.Double(group.target / tech.dbu);
      json.Key("members");
      json.StartArray();
      for (int i : group.nodes) {
        json.String(macro_name(i));
      }
      json.EndArray();
      json.EndObject();
    }
    json.EndArray();
    json.Key("macros");
    json.StartArray();
    for (size_t i = 0; i < v.cells.size(); ++i) {
      if (!v.design.node_macro[i]) {
        continue;
      }
      const auto& cell = v.cells[i];
      const auto owner = v.cohesion_owners.find(cell.name);
      json.StartObject();
      json.Key("name");
      json.String(cell.name.c_str());
      json.Key("master");
      json.String(cell.macro.c_str());
      json.Key("color");
      json.String(owner == v.cohesion_owners.end() ? "" : owner->second.c_str());
      json.Key("class");
      json.Int(v.design.node_align_class[i]);
      json.EndObject();
    }
    json.EndArray();
    json.EndObject();
    fs::create_directories(options.output_dir);
    std::ofstream output(options.output_dir + "/alignment.json");
    if (!(output << buffer.GetString() << '\n')) {
      throw std::runtime_error("cannot write macro alignment report");
    }
  }
  if (options.cohesion > 0) {
    std::map<std::string, std::vector<const Cell*>> groups;
    for (const auto& c : v.cells) {
      if (auto found = v.cohesion_owners.find(c.name); found != v.cohesion_owners.end()) {
        groups[found->second].push_back(&c);
      }
    }
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
    json.StartObject();
    json.Key("coefficient_per_um");
    json.Double(options.cohesion);
    json.Key("schedule");
    json.String("linear zero to coefficient during final GP; IO prototype unchanged");
    json.Key("groups");
    json.StartArray();
    for (const auto& [key, members] : groups) {
      if (members.size() < 2) {
        continue;
      }
      json.StartObject();
      json.Key("key");
      json.String(key.c_str());
      json.Key("macro_members");
      json.Uint(std::count_if(members.begin(), members.end(), [&](const auto* c) { return !tech.macros.at(c->macro).klass.starts_with("CORE"); }));
      json.Key("nodes");
      json.StartArray();
      for (const auto* c : members) {
        json.String(c->name.c_str());
      }
      json.EndArray();
      json.EndObject();
    }
    json.EndArray();
    json.EndObject();
    std::ofstream output(options.output_dir + "/cohesion_groups.json");
    if (!(output << buffer.GetString() << '\n')) {
      throw std::runtime_error("cannot write cohesion groups");
    }
  }
  if (macro_run) {
    // Reconcile the report's original array order with the host's final row
    // orientations and any standard-cell ECO/cache legalization.
    for (size_t i = 0; i < macro_report_info.size(); ++i) {
      const auto& n = macro_report_info[i];
      if (n.io) {
        auto terminal = v.terminal.at(n.name.substr(4));
        macro_report_design.node_x[i] = v.fp.terminals[terminal].x;
        macro_report_design.node_y[i] = v.fp.terminals[terminal].y;
      } else {
        const auto& c = v.cells[v.cell.at(n.name)];
        macro_report_design.node_x[i] = c.place.x;
        macro_report_design.node_y[i] = c.place.y;
        macro_report_design.node_orientation[i] = native_orientation(c.place.orientation);
      }
    }
    // Net and pin CSR order is invariant under cell-array permutation.
    macro_report_design.pin_offset_x = v.design.pin_offset_x;
    macro_report_design.pin_offset_y = v.design.pin_offset_y;
    write_macro_report(*macro_run, macro_report_design, macro_report_info, options, tech.dbu);
  } else if (!options.timing_seed) {
    std::error_code error;
    fs::remove(options.output_dir + "/macro_topology.json", error);
    fs::remove(options.output_dir + "/h2d.png", error);
  }

  if (memories.empty()) {
    std::error_code error;
    fs::remove(options.output_dir + "/memory_proxies.lef", error);
  }
  if (!memories.empty()) {
    std::ofstream lef(options.output_dir + "/memory_proxies.lef");
    lef << proxy_lef;
    if (!lef) {
      throw std::runtime_error("cannot write memory proxy LEF");
    }
  }
  const auto def = options.output_dir + "/out.def";
  if (handoff_grid) {
    v.fp = std::move(*handoff_grid);
    write_power_grid_report(v.fp, *pg_profile, options.output_dir + "/power_grid.json", &handoff_channel_stats);
  } else if (final_handoff) {
    std::error_code error;
    fs::remove(options.output_dir + "/power_grid.json", error);
  }
  if (const auto input = hint_input(); input || (options.full && !options.timing_seed && !options.retain_placement)) {
    metadata::Bundle out(input ? input->json() : "[]");
    if (v.chunk_plan) {
      result.accepted_chunk_plan = v.chunk_plan;
      rapidjson::Document planned;
      planned.Parse<rapidjson::kParseFullPrecisionFlag>(v.chunk_plan->c_str());
      out.replace(planned);
      Chunk_measure occupancy(planned);
      std::map<std::string, std::string, std::less<>> color_ids;
      for (const auto& row : planned["chunks"].GetArray()) {
        for (const auto& member : row["members"].GetArray()) {
          if (!member["macro"].GetBool()) {
            color_ids.emplace(member["id"].GetString(), member["id"].GetString());
          }
        }
      }
      for (const auto& c : v.cells) {
        const bool macro = ph::hard_macro(tech.macros.at(c.macro));
        if (ph::placement_mask({c.name, c.macro, c.place}, tech) != ph::Placement_mask::none) {
          continue;
        }
        auto raw = macro ? std::string_view{} : gu::Color_group::has(c.node) ? std::string_view(gu::Color_group::text(c.node)) : c.block.view();
        auto it = color_ids.find(raw);
        if (it == color_ids.end()) {
          it = color_ids.emplace(raw, gu::logical_hier_name(raw, true)).first;
        }
        occupancy.cell({double(c.place.x), double(c.place.y), double(c.place.x + c.place.width), double(c.place.y + c.place.height)}, macro, it->second);
      }
      auto observed = occupancy.record(hint_design);
      out.replace(observed);
      v.chunk_results = metadata::canonical(observed);
    }
    if (placement_hints) {
      placement_hints->rebind(hint_objects());
      placement_hints->note_centroids(centroid_stage->last);
      placement_hints->append_results(out, v.design);
    }
    set_macro_state(out, hint_design, tech, v.fp);
    if (options.chunk_predictor) {
      options.chunk_predictor->append_evidence(out);
    }
    out.write(options.output_dir + "/metadata.json");
  }
  if (options.full && !options.timing_seed && !options.retain_placement) {
    if (options.has_physical_clock_tree()) {
      Clock_driver_pins seen;
      for (auto& net : v.fp.nets) {
        for (const auto& pin : net.connections) {
          const auto driver = options.clock_net_drivers->find({pin.instance, pin.pin});
          if (driver == options.clock_net_drivers->end()) {
            continue;
          }
          if (!seen.insert(*driver).second) {
            throw std::runtime_error("duplicate physical clock driver " + ph::connection_label(pin));
          }
          net.use = "CLOCK";
        }
      }
      if (seen.size() != options.clock_net_drivers->size()) {
        for (const auto& [inst, pin] : *options.clock_net_drivers) {
          if (!seen.contains({inst, pin})) {
            throw std::runtime_error("final DEF lost physical clock driver " + ph::connection_label({inst, pin}));
          }
        }
      }
    }
    ph::write_def(v.fp, def);
    ph::verify_def_roundtrip(v.fp, ph::read_def(def, &v.fp));
    if (options.chunk_frames && !options.learning_probe && options.completed_stage == Placement_stage::macro) {
      if (!macro_plan) {
        throw std::invalid_argument("cannot export workers without an accepted chunk macro plan");
      }
      std::map<Name, int> homes;
      for (size_t i = 0; i < macro_plan->owners.size(); ++i) {
        const int owner = macro_plan->owners[i];
        if (owner >= 0) {
          homes.emplace(v.cells.at(i).name, macro_plan->plan.home.at(owner));
        }
      }
      auto grid = pg_profile;
      auto* policy = tech_profile;
      if (!grid && options.chunk_auto_grid) {
        if (const auto* profile = ph::detect_tech_profile(tech, ph::Tech_policy::power_grid)) {
          grid = power_grid_profile(*profile);
          grid->tolerate_macro_pin_overlap = options.pg_tolerate_macro_pin_overlap;
          policy = profile;
        }
      }
      write_chunk_frames(options.output_dir + "/workers", tech, v.fp, macro_plan->plan, homes, prects_networks(tech, v.fp, v.prects).clock_nets, v.prects,
                         grid ? &*grid : nullptr, policy, 1 - options.route_layer_adjustment);
    }
  } else {
    std::error_code ec;
    fs::remove(def, ec);
  }
  if (metrics.density_weight > 0) {
    result.gp_density_weight = metrics.density_weight;
  }
  result.gp_bins = metrics.bins_x;
  result.gp_fillers = metrics.filler_count > 0;
  result.boundary_refined = boundary_pins.has_value();
  result.cells_legal = metrics.legal;
  result.unknown_const_tied = resolver.unknown_tied();
  result.qor = std::format(
      R"({{"schema_version":1,"kind":"placement","mode":"{}","legal":{},"gp_converged":{},"gp_overflow":{},"hpwl_um":{},"initial_hpwl_um":{},"cells":{},"nets":{},"estimated_macros":{},"virtual_fillers":{},"density_constraint":"soft","timing_model":"{}","timing_approximate":{},"rc_identity":"{}","incremental":{{"enabled":{},"hit":{},"reused_blocks":{},"changed_blocks":{}}}}})",
      options.retain_placement ? "timing_snapshot"
      : options.timing_seed    ? "post_synthesis_estimated_wire"
      : options.full           ? "full"
                               : "gp",
      (options.timing_seed || options.retain_placement) ? "false"
      : options.full && !provisional_cells              ? "true"
                                                        : (metrics.legal ? "true" : "false"),
      metrics.converged ? "true" : "false", cache.hit ? "null" : std::format("{:.9g}", metrics.overflow),
      [&] {
        auto d = v.design;
        std::fill(d.net_weights.begin(), d.net_weights.end(), 1);
        return dp::hpwl(d) / tech.dbu;
      }(),
      initial_hpwl / tech.dbu, v.cells.size(), v.nets.size(), memories.size(), options.virtual_fillers ? "true" : "false",
      result.parasitics ? "placement_rc" : "none", result.parasitics && result.parasitics->approximate ? "true" : "false",
      result.parasitics ? result.parasitics->identity : std::string{}, cache_path.empty() ? "false" : "true", cache.hit ? "true" : "false", cache.reused,
      cache.changed);
  {
    rapidjson::Document json;
    json.Parse(result.qor.c_str());
    auto& allocator = json.GetAllocator();
    rapidjson::Value technology_statistics(rapidjson::kObjectType);
    technology_statistics.AddMember("liberty_file_reads", uint64_t(options.technology().cells.file_reads), allocator);
    technology_statistics.AddMember("lef_parses", uint64_t(options.lefs.size()), allocator);
    technology_statistics.AddMember("lef_hash_reads", uint64_t(options.lefs.size()), allocator);
    json.AddMember("technology_snapshot", technology_statistics, allocator);
    json.AddMember("gp_iterations", metrics.iterations, allocator);
    if (!metrics.history.empty()) {
      // How much longer the wires are at the sample that the solve returns than they were at their shortest on the way.
      const auto shortest = std::ranges::min(metrics.history, {}, &dp::GpSample::hpwl).hpwl;
      const auto returned = std::ranges::find(metrics.history, metrics.selected_iteration, &dp::GpSample::iteration);
      const auto wires = (returned == metrics.history.end() ? metrics.history.back() : *returned).hpwl;
      json.AddMember("gp_wire_growth", shortest > 0 ? wires / shortest : 1., allocator);
    }
    json.AddMember("gp_target_density", control.target_density, allocator);
    // Measure cell occupancy on the area left by the oriented macros and
    // their final clearance. Clip to the core and count shared margins once.
    const auto& layout = v.design.layout;
    const ph::Rect core{layout.xl, layout.yl, layout.xh, layout.yh};
    const auto& die = v.fp.die;
    json.AddMember("die_area_um2", (die.xh - die.xl) * (die.yh - die.yl) / tech.dbu / tech.dbu, allocator);
    double cell_footprint = 0, hard_footprint = 0;
    std::vector<ph::Rect> reserved;
    // A worker uses a rectangular solver frame. Remove the pieces owned
    // by other workers before accounting for the local macro clearances.
    double outside = 0;
    if (options.legroute_options.exclusions_block_routing) {
      const auto& cuts = v.original_row_frame ? v.original_row_frame->blockages : v.fp.blockages;
      for (const auto& b : cuts) {
        if (!b.soft) {
          reserved.insert(reserved.end(), b.rectangles.begin(), b.rectangles.end());
        }
      }
      outside = covered_area({}, reserved, core);
    }
    const double core_area = (core.xh - core.xl) * (core.yh - core.yl) - outside;
    for (const auto& c : v.cells) {
      const auto& p = c.place;
      const double footprint = double(p.width) * p.height;
      if (ph::hard_macro(tech.macros.at(c.macro))) {
        hard_footprint += footprint;
        const auto margin = gcell::margin_for(v.macro_halos, c.name.view(), v.halo_x, v.halo_y);
        reserved.push_back(margin.expand(ph::Rect{double(p.x), double(p.y), double(p.x + p.width), double(p.y + p.height)}));
      } else {
        cell_footprint += footprint;
      }
    }
    const double excluded = covered_area({}, reserved, core) - outside;
    const double available = std::max(0., core_area - excluded);
    json.AddMember("macro_reserved_area_um2", excluded / tech.dbu / tech.dbu, allocator);
    json.AddMember("cell_available_area_um2", available / tech.dbu / tech.dbu, allocator);
    json.AddMember("core_area_um2", core_area / tech.dbu / tech.dbu, allocator);
    json.AddMember("hard_macro_area_um2", hard_footprint / tech.dbu / tech.dbu, allocator);
    json.AddMember("cell_area_um2", cell_footprint / tech.dbu / tech.dbu, allocator);
    if (available > 0) {
      json.AddMember("cell_density", cell_footprint / available, allocator);
    }
    json.AddMember("gp_overflow_floor", cache.hit ? rapidjson::Value() : rapidjson::Value(metrics.overflow_floor), allocator);
    json.AddMember("gp_density_ready_iteration", metrics.density_iteration, allocator);
    json.AddMember("gp_continuation_iteration", metrics.continuation_deadline, allocator);
    json.AddMember("gp_objective_converged", metrics.objective_converged, allocator);
    json.AddMember("gp_timing_satisfied", options.gp_rank ? rapidjson::Value() : rapidjson::Value(metrics.timing_satisfied), allocator);
    const char* stop_reason = cache.hit                                                                   ? "cache_hit"
                              : options.timing_seed || options.retain_placement                           ? "snapshot"
                              : metrics.converged                                                         ? "converged"
                              : metrics.density_stalled && metrics.overflow_floor > control.stop_overflow ? "density_infeasible"
                              : metrics.density_stalled                                                   ? "density_stalled"
                              : metrics.route_stalled                                                     ? "route_stalled"
                              : metrics.post_density_plateau                                              ? "post_density_plateau"
                              : metrics.continuation_limit                                                ? "continuation_limit"
                              : metrics.iterations >= control.max_iterations                              ? "iteration_limit"
                                                                                                          : "stopped";
    json.AddMember("gp_stop_reason", rapidjson::Value(stop_reason, allocator), allocator);
    json.AddMember("route_model", cache.hit ? rapidjson::Value(rapidjson::kNullType) : rapidjson::Value(dp::route_model_name(metrics.route_model), allocator),
                   allocator);
    json.AddMember("untied_loads", uint64_t(untied_loads[0] + untied_loads[1]), allocator);
    json.AddMember("cells_legalized", options.full && !provisional_cells && !options.timing_seed && !options.retain_placement, allocator);
    if (plan_outcome) {
      // The selected legroute plan round and what its global route could not fit (0 everywhere: the route fits).
      const auto& route = plan_outcome->report;
      rapidjson::Document plan_json(&allocator);
      plan_json.Parse(legroute_plan_json(route).c_str());
      plan_json.AddMember("selected_round", plan_outcome->selected, allocator);
      plan_json.AddMember("rounds_run", plan_outcome->rounds_run, allocator);
      plan_json.AddMember("moved_cells", uint64_t(plan_outcome->moved_cells), allocator);
      plan_json.AddMember("overflow_left", route.residual() != 0, allocator);
      plan_json.AddMember("gate_resumes", plan_outcome->gate_resumes, allocator);
      plan_json.AddMember("gate_gp_seconds", plan_outcome->gate_gp_seconds, allocator);
      plan_json.AddMember("gate_seconds", plan_outcome->gate_seconds, allocator);
      plan_json.AddMember("gate_stop", rapidjson::Value(plan_outcome->gate_stop.c_str(), allocator), allocator);
      plan_json.AddMember("gate_cut", rapidjson::Value(plan_outcome->gate_cut.c_str(), allocator), allocator);
      if (!plan_outcome->short_json.empty()) {
        rapidjson::Document short_doc(&allocator);
        short_doc.Parse(plan_outcome->short_json.c_str());
        if (!short_doc.HasParseError()) {
          plan_json.AddMember("short", rapidjson::Value(short_doc, allocator), allocator);
        }
      }
      if (!plan_outcome->failure_json.empty()) {
        rapidjson::Document failure_doc(&allocator);
        failure_doc.Parse(plan_outcome->failure_json.c_str());
        if (!failure_doc.HasParseError()) {
          plan_json.AddMember("failure", rapidjson::Value(failure_doc, allocator), allocator);
        }
      }
      if (!plan_outcome->comfort_failure_json.empty()) {
        rapidjson::Document comfort_doc(&allocator);
        comfort_doc.Parse(plan_outcome->comfort_failure_json.c_str());
        if (!comfort_doc.HasParseError()) {
          plan_json.AddMember("comfort_failure", rapidjson::Value(comfort_doc, allocator), allocator);
        }
      }
      plan_json.AddMember("verdict_seconds", plan_outcome->verdict_seconds, allocator);
      json.AddMember("legroute", plan_json, allocator);
    }
    json.AddMember("macro_gp_timing_for_resynthesis", bool(result.macro_gp_timing), allocator);
    json["virtual_fillers"].SetBool(options.virtual_fillers);
    if (options.macro_anchor.enabled) {
      json.AddMember("macro_anchor", true, allocator);
    }
    if (metrics.magnet) {
      const auto& magnet = *metrics.magnet;
      rapidjson::Value details(rapidjson::kObjectType), shape(rapidjson::kArrayType);
      size_t members = 0, rounds = 0;
      double largest_area = 0, largest_width = 0, largest_height = 0;
      for (const auto& attempt : magnet.rounds) {
        rounds += attempt.reason == "merged";
      }
      for (const auto& group : magnet.mapping.groups) {
        members += group.members.size();
        double xl = std::numeric_limits<double>::infinity(), yl = xl, xh = -xl, yh = -xl;
        for (const auto& member : group.members) {
          const auto i = member.source;
          xl = std::min(xl, v.design.node_x[i]);
          yl = std::min(yl, v.design.node_y[i]);
          xh = std::max(xh, v.design.node_x[i] + v.design.node_size_x[i]);
          yh = std::max(yh, v.design.node_y[i] + v.design.node_size_y[i]);
        }
        if ((xh - xl) * (yh - yl) > largest_area) {
          largest_area = (xh - xl) * (yh - yl);
          largest_width = xh - xl;
          largest_height = yh - yl;
        }
      }
      shape.PushBack(largest_width / tech.dbu, allocator).PushBack(largest_height / tech.dbu, allocator);
      details.AddMember("rounds", uint64_t(rounds), allocator);
      details.AddMember("groups", uint64_t(magnet.mapping.groups.size()), allocator);
      details.AddMember("members", uint64_t(members), allocator);
      details.AddMember("largest_shape_um", shape, allocator);
      details.AddMember("stopped_settled", magnet.stopped_settled, allocator);
      details.AddMember("seconds", metrics.magnet_seconds, allocator);
      json.AddMember("macro_magnet", details, allocator);
      std::vector<std::string> names;
      for (const auto& cell : v.cells) {
        names.push_back(cell.name);
      }
      write_magnet_report(magnet, names, tech.dbu, options.output_dir);
    }
    if (macro_replay) {
      macro_replay->motion_history = std::move(macro_replay_motion->report->motion_history);
      std::vector<std::string> names;
      for (const auto& cell : v.cells) {
        names.push_back(cell.name);
      }
      write_magnet_report(*macro_replay, names, tech.dbu, options.output_dir);
    }

    json.AddMember("preserve_imported_ties", options.preserve_imported_ties, allocator);
    rapidjson::Value controls(rapidjson::kObjectType), ports(rapidjson::kArrayType), pins(rapidjson::kArrayType);
    rapidjson::Value reset_ports(rapidjson::kArrayType), reset_pins(rapidjson::kArrayType);
    for (const auto& name : v.prects.ports) {
      ports.PushBack(rapidjson::Value(name.c_str(), allocator), allocator);
    }
    for (const auto& name : v.prects.pins) {
      pins.PushBack(rapidjson::Value(name.c_str(), allocator), allocator);
    }
    for (const auto& name : v.prects.reset_ports) {
      reset_ports.PushBack(rapidjson::Value(name.c_str(), allocator), allocator);
    }
    for (const auto& name : v.prects.reset_pins) {
      reset_pins.PushBack(rapidjson::Value(name.c_str(), allocator), allocator);
    }
    controls.AddMember("override", v.prects.override_controls, allocator);
    controls.AddMember("ports", ports, allocator);
    controls.AddMember("pins", pins, allocator);
    controls.AddMember("reset_ports", reset_ports, allocator);
    controls.AddMember("reset_pins", reset_pins, allocator);
    controls.AddMember("ignored_nets", uint64_t(std::count(v.ignored.ignored.begin(), v.ignored.ignored.end(), true)), allocator);
    json.AddMember("prects_controls", controls, allocator);
    if (options.growth_budget) {
      rapidjson::Document growth;
      growth.Parse(growth_budget_report(*result.graph, options).c_str());
      json.AddMember("growth_budget", rapidjson::Value(growth, allocator), allocator);
    }
    json.AddMember("macro_fill_cell_space", control.filler_cell_space, allocator);
    json.AddMember("macro_filler_fraction", control.filler_macro_fraction, allocator);
    json.AddMember("virtual_filler_count", metrics.filler_count, allocator);
    json.AddMember("virtual_filler_area_um2", metrics.filler_area / tech.dbu / tech.dbu, allocator);
    json.AddMember("virtual_filler_size_x_um", metrics.filler_size_x / tech.dbu, allocator);
    json.AddMember("virtual_filler_size_y_um", metrics.filler_size_y / tech.dbu, allocator);
    json.AddMember("virtual_filler_count_limited", metrics.filler_count_limited, allocator);
    rapidjson::Value halo(rapidjson::kObjectType);
    halo.AddMember("x_um", cell_halo_x, allocator);
    halo.AddMember("y_um", cell_halo_y, allocator);
    halo.AddMember("x_dbu", v.halo_x, allocator);
    halo.AddMember("y_dbu", v.halo_y, allocator);
    halo.AddMember("macros",
                   static_cast<uint64_t>(std::count_if(v.cells.begin(), v.cells.end(),
                                                       [&](const Cell& c) { return (v.halo_x || v.halo_y) && ph::hard_macro(tech.macros.at(c.macro)); })),
                   allocator);
    json.AddMember("halo", halo, allocator);
    rapidjson::Value channel(rapidjson::kObjectType);
    channel.AddMember("x_um", double(v.channel_x) / tech.dbu, allocator);
    channel.AddMember("y_um", double(v.channel_y) / tech.dbu, allocator);
    channel.AddMember("x_dbu", v.channel_x, allocator);
    channel.AddMember("y_dbu", v.channel_y, allocator);
    channel.AddMember("auto", !options.macro_channel, allocator);
    json.AddMember("macro_channel", channel, allocator);
    {
      rapidjson::Value pdn(rapidjson::kObjectType);
      const auto used_level = v.pdn_ladder.empty() ? requested_pdn_level(options) : v.pdn_ladder[v.pdn_level].level;
      pdn.AddMember("mode", rapidjson::Value(options.macro_pdn.c_str(), allocator), allocator);
      pdn.AddMember("requested", rapidjson::Value(options.macro_pdn.c_str(), allocator), allocator);
      pdn.AddMember("used_level", rapidjson::StringRef(pg_macro_level_name(used_level)), allocator);
      pdn.AddMember("degraded", options.macro_pdn == "auto" && v.pdn_rules && used_level != Pg_macro_level::gap, allocator);
      {
        rapidjson::Value attempts(rapidjson::kArrayType);
        auto tried = v.pdn_attempts;
        if (!v.pdn_ladder.empty() && (tried.empty() || tried.back().result != "frame")) {
          const auto& used = v.pdn_ladder[v.pdn_level];
          tried.push_back({used.level, used.channel_x, used.channel_y, "used"});
        }
        for (const auto& a : tried) {
          rapidjson::Value entry(rapidjson::kObjectType);
          entry.AddMember("level", rapidjson::StringRef(pg_macro_level_name(a.level)), allocator);
          entry.AddMember("channel_x_um", double(a.channel_x) / tech.dbu, allocator);
          entry.AddMember("channel_y_um", double(a.channel_y) / tech.dbu, allocator);
          entry.AddMember("result", rapidjson::Value(a.result.c_str(), allocator), allocator);
          attempts.PushBack(entry, allocator);
        }
        pdn.AddMember("attempts", attempts, allocator);
      }
      pdn.AddMember("active", v.pdn_rules.has_value() && used_level != Pg_macro_level::off, allocator);
      if (v.pdn_rules) {
        const char* axes[] = {"x", "y"};
        const auto lattice = macro_pdn_alignment(v, tech);
        for (int axis = 0; axis < 2; ++axis) {
          const auto& rule = v.pdn_rules->gap[axis];
          rapidjson::Value a(rapidjson::kObjectType);
          const char* kind = rule.kind == Pg_gap_rule::Kind::lattice ? "lattice" : rule.kind == Pg_gap_rule::Kind::feeder ? "feeder" : "none";
          a.AddMember("kind", rapidjson::StringRef(kind), allocator);
          a.AddMember("source", rapidjson::Value(rule.source.c_str(), allocator), allocator);
          a.AddMember("feed", rapidjson::Value(rule.feed.c_str(), allocator), allocator);
          a.AddMember("required_um", pg_macro_requirement(rule, used_level), allocator);
          a.AddMember("aligned_um", rule.aligned, allocator);
          a.AddMember("any_phase_um", rule.any_phase, allocator);
          if (lattice && lattice->axis[axis]) {
            // Hard macros whose final edges the strap lattice does not admit.
            const auto& l = *lattice->axis[axis];
            int64_t core_lo = std::numeric_limits<int64_t>::max(), core_hi = std::numeric_limits<int64_t>::min();
            for (const auto& row : v.fp.rows) {
              const auto height = std::llround(tech.sites.at(row.site).height * tech.dbu);
              core_lo = std::min<int64_t>(core_lo, axis ? row.y : row.x);
              core_hi = std::max<int64_t>(core_hi, axis ? row.y + height : row.x + row.count * row.step);
            }
            uint64_t unaligned = 0;
            for (const auto& c : v.cells) {
              const auto& master = tech.macros.at(c.macro);
              if (!master.klass.starts_with("BLOCK") || ph::soft_block(master)) {
                continue;  // pads, covers and end caps are not lattice macros
              }
              const auto low = axis ? c.place.y : c.place.x, size = axis ? c.place.height : c.place.width;
              unaligned += !l.allows(low, low + size, core_lo, core_hi);
            }
            a.AddMember("lattice_origin_um", double(l.origin) / tech.dbu, allocator);
            a.AddMember("unaligned_macros", unaligned, allocator);
          }
          pdn.AddMember(rapidjson::StringRef(axes[axis]), a, allocator);
        }
        pdn.AddMember("alignments", v.pdn_alignments, allocator);
        pdn.AddMember("alignment_fallbacks", v.pdn_fallbacks, allocator);
      }
      json.AddMember("macro_pdn", pdn, allocator);
    }
    if (options.macro_edge_snap) {
      rapidjson::Value edge(rapidjson::kObjectType);
      edge.AddMember("x_um", double(std::max<int64_t>(0, v.edge_snap_x)) / tech.dbu, allocator);
      edge.AddMember("y_um", double(std::max<int64_t>(0, v.edge_snap_y)) / tech.dbu, allocator);
      edge.AddMember("auto_x", options.macro_edge_snap->first < 0, allocator);
      edge.AddMember("auto_y", options.macro_edge_snap->second < 0, allocator);
      edge.AddMember("moved_macros", v.edge_snap_moved, allocator);
      edge.AddMember("axis_moves", v.edge_snap_moves, allocator);
      edge.AddMember("distance_um", double(v.edge_snap_distance) / tech.dbu, allocator);
      json.AddMember("macro_edge_snap", edge, allocator);
    }
    if (options.macro_refine_rounds) {
      rapidjson::Value refine(rapidjson::kObjectType), rounds(rapidjson::kArrayType);
      refine.AddMember("rounds", options.macro_refine_rounds, allocator);
      refine.AddMember("iterations", options.macro_refine_iterations, allocator);
      for (const auto& r : v.refine_rounds) {
        rapidjson::Value j(rapidjson::kObjectType);
        j.AddMember("gp_iterations", r.iterations, allocator);  // -1: the round failed and was dropped
        j.AddMember("rejected", r.rejected, allocator);
        j.AddMember("hpwl_um", r.hpwl / tech.dbu, allocator);
        j.AddMember("overflow", r.overflow, allocator);
        j.AddMember("density_weight", r.density_weight, allocator);
        j.AddMember("dead_um2", r.dead_area < 0 ? -1.0 : double(r.dead_area) / tech.dbu / tech.dbu, allocator);
        j.AddMember("moved_macros", r.moved_macros, allocator);
        j.AddMember("macro_displacement_um", double(r.macro_displacement) / tech.dbu, allocator);
        rounds.PushBack(j, allocator);
      }
      refine.AddMember("history", rounds, allocator);
      json.AddMember("macro_refine", refine, allocator);
    }
    if (options.macro_dead_space) {
      json.AddMember("macro_dead_space", dead_space_json(v, tech, v.design, *options.macro_dead_space, allocator), allocator);
    }
    if (options.cell_halo) {
      rapidjson::Value macro_halo_json(rapidjson::kObjectType), cell_halo_json(rapidjson::kObjectType);
      macro_halo_json.AddMember("x_um", options.halo_x, allocator);
      macro_halo_json.AddMember("y_um", options.halo_y, allocator);
      macro_halo_json.AddMember("x_dbu", macro_halo(options.halo_x, tech.dbu, sw), allocator);
      macro_halo_json.AddMember("y_dbu", macro_halo(options.halo_y, tech.dbu, rh), allocator);
      cell_halo_json.AddMember("x_um", options.cell_halo->first, allocator);
      cell_halo_json.AddMember("y_um", options.cell_halo->second, allocator);
      cell_halo_json.AddMember("active", options.cell_stage && !options.timing_seed && !options.retain_placement, allocator);
      cell_halo_json.AddMember("effective_x_um", cell_halo_x, allocator);
      cell_halo_json.AddMember("effective_y_um", cell_halo_y, allocator);
      json.AddMember("macro_halo", macro_halo_json, allocator);
      json.AddMember("cell_halo", cell_halo_json, allocator);
    }

    if (options.reset_fanout) {
      rapidjson::Value tree(rapidjson::kObjectType);
      tree.AddMember("fanout", options.reset_fanout, allocator);
      // nets/sinks/added/levels describe this call; the seed placement of a timing-driven run already built the
      // tree, so `buffers` counts the tree cells present in the placed netlist.
      tree.AddMember("nets", reset_tree.nets, allocator);
      tree.AddMember("sinks", reset_tree.sinks, allocator);
      tree.AddMember("added", reset_tree.buffers, allocator);
      tree.AddMember("buffers",
                     static_cast<uint64_t>(std::count_if(v.cells.begin(), v.cells.end(), [](const Cell& c) { return is_reset_tree_buffer(c.name); })),
                     allocator);
      tree.AddMember("levels", reset_tree.levels, allocator);
      tree.AddMember("skipped", reset_tree.skipped, allocator);
      json.AddMember("reset_tree", tree, allocator);
    }
    if (use_pcrs) {
      const auto flops = std::ranges::count_if(v.cells, [](const Cell& cell) { return pcrs::instance_leaf(cell.name).starts_with("__pcrs_rstf"); });
      pcrs::write_qor(json, pcrs_stats, options.reset_fanout, flops);
    }
    if (macro_run) {
      rapidjson::Value macro(rapidjson::kObjectType);
      macro.AddMember("mode", "h2d", allocator);
      macro.AddMember("cache_hit", macro_run->cache_hit, allocator);
      macro.AddMember("groups", static_cast<uint64_t>(macro_run->result.topology.groups.size()), allocator);
      macro.AddMember("iterations", static_cast<uint64_t>(macro_run->result.iterations.size()), allocator);
      macro.AddMember("legal", true, allocator);
      macro.AddMember("topology_file", "macro_topology.json", allocator);
      macro.AddMember("image_file", "h2d.png", allocator);
      json.AddMember("macro", macro, allocator);
    }

    rapidjson::Document details;
    const auto text = std::format(
        R"({{"used":{},"single_cell":{},"released_locks":{},"attempts":{},"moved_cells":{},"max_displacement_um":{},"window_dbu":[{},{},{},{}]}})", eco.used,
        eco.single_cell, eco.released_locks, eco.attempts, eco.moved, eco.max_displacement_um, eco.window.xl, eco.window.yl, eco.window.xh, eco.window.yh);
    details.Parse(text.c_str());
    if (options.eco_connectivity_weight > 0) {
      auto& a = details.GetAllocator();
      rapidjson::Value connectivity(rapidjson::kObjectType);
      connectivity.AddMember("weight", options.eco_connectivity_weight, a);
      connectivity.AddMember("nets", static_cast<uint64_t>(eco.connectivity_nets), a);
      connectivity.AddMember("dirty_pins", static_cast<uint64_t>(eco.connectivity_pins), a);
      connectivity.AddMember("candidate_sites", static_cast<uint64_t>(eco.candidate_sites), a);
      connectivity.AddMember("candidate_rows", static_cast<uint64_t>(eco.candidate_rows), a);
      connectivity.AddMember("search_seconds", eco.connectivity_seconds, a);
      details.AddMember("connectivity", connectivity, a);
    }
    if (!options.eco_trace_cells.empty()) {
      auto& trace_allocator = details.GetAllocator();
      rapidjson::Value traces(rapidjson::kArrayType);
      for (const auto& entry : eco.trace) {
        rapidjson::Value item(rapidjson::kObjectType);
        item.AddMember("name", rapidjson::Value(entry.name.c_str(), trace_allocator), trace_allocator);
        item.AddMember("master", rapidjson::Value(entry.master.c_str(), trace_allocator), trace_allocator);
        item.AddMember("edit_order", static_cast<uint64_t>(entry.order), trace_allocator);
        item.AddMember("row_index", static_cast<uint64_t>(entry.row), trace_allocator);
        const auto pair = [&](int64_t a, int64_t b) {
          rapidjson::Value values(rapidjson::kArrayType);
          values.PushBack(a, trace_allocator).PushBack(b, trace_allocator);
          return values;
        };
        item.AddMember("seed_dbu", pair(entry.seed.x, entry.seed.y), trace_allocator);
        item.AddMember("chosen_dbu", pair(entry.chosen.x, entry.chosen.y), trace_allocator);
        item.AddMember("gap_dbu", pair(entry.gap_lo, entry.gap_hi), trace_allocator);
        item.AddMember("row_y_dbu", entry.chosen.y, trace_allocator);
        item.AddMember("displacement_um", (std::abs(double(entry.chosen.x - entry.seed.x)) + std::abs(double(entry.chosen.y - entry.seed.y))) / tech.dbu,
                       trace_allocator);
        traces.PushBack(item, trace_allocator);
      }
      details.AddMember("trace", traces, trace_allocator);
    }
    json.AddMember("eco", rapidjson::Value(details, json.GetAllocator()), json.GetAllocator());
    if (sat_report) {
      rapidjson::Value sat(rapidjson::kObjectType);
      sat.AddMember("stage", "final_cell", allocator);
      sat.AddMember("accepted", static_cast<uint64_t>(sat_report->accepted.size()), allocator);
      sat.AddMember("retained", static_cast<uint64_t>(sat_retained), allocator);
      sat.AddMember("windows", sat_report->windows, allocator);
      sat.AddMember("unknown", sat_report->unknown, allocator);
      sat.AddMember("seconds", sat_report->seconds, allocator);
      sat_window_statistics(sat, *sat_report, options.satlegalize_options, allocator);
      rapidjson::Value relations(rapidjson::kArrayType);
      for (size_t i = 0; i < sat_retained; ++i) {
        const auto& pair = sat_report->accepted[i];
        rapidjson::Value relation(rapidjson::kObjectType);
        relation.AddMember("first", rapidjson::Value(v.cells.at(pair.first).name.c_str(), allocator), allocator);
        relation.AddMember("first_pin", rapidjson::Value(pair.first_pin.c_str(), allocator), allocator);
        relation.AddMember("second", rapidjson::Value(v.cells.at(pair.second).name.c_str(), allocator), allocator);
        relation.AddMember("second_pin", rapidjson::Value(pair.second_pin.c_str(), allocator), allocator);
        relations.PushBack(relation, allocator);
      }
      sat.AddMember("relations", relations, allocator);
      json.AddMember("satlegalize", sat, allocator);
    }
    if (multirow_report) {
      // The anchor prepass of the two-row cells; start parity counts from the
      // first core row, as the row-access convention does.
      rapidjson::Value multirow(rapidjson::kObjectType);
      multirow.AddMember("cells", static_cast<uint64_t>(multirow_report->anchors.size()), allocator);
      multirow.AddMember("even_starts", static_cast<uint64_t>(multirow_report->even_starts), allocator);
      multirow.AddMember("odd_starts", static_cast<uint64_t>(multirow_report->odd_starts), allocator);
      multirow.AddMember("rail_twins", static_cast<uint64_t>(multirow_report->rail_twins), allocator);
      multirow.AddMember("candidates", static_cast<uint64_t>(multirow_report->candidates), allocator);
      multirow.AddMember("full_core_scans", static_cast<uint64_t>(multirow_report->full_core_scans), allocator);
      multirow.AddMember("work", multirow_report->work, allocator);
      multirow.AddMember("total_displacement_um", multirow_report->total_displacement_um, allocator);
      multirow.AddMember("max_displacement_um", multirow_report->max_displacement_um, allocator);
      multirow.AddMember("templates", static_cast<uint64_t>(options.multirow_templates.size()), allocator);
      multirow.AddMember(
          "row_access", options.row_access ? rapidjson::Value(options.row_access->name.c_str(), allocator) : rapidjson::Value(rapidjson::kNullType), allocator);
      json.AddMember("multirow", multirow, allocator);
    }
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
    json.Accept(writer);
    result.qor = buffer.GetString();
  }
  {
    std::ofstream out(options.output_dir + "/qor.json");
    out << result.qor << '\n';
    if (!out) {
      throw std::runtime_error("cannot write placement QoR");
    }
  }
  if (options.full && !options.timing_seed && !options.fp_place) {
    save_cache(v, cache_path, env, hashes);
    if (!cache_path.empty()) {
      ph::write_def(v.fp, options.cache_dir + "/floorplan.def");
    }
  }
  for (const auto& driver : v.drivers) {
    const auto name = driver.label();
    if (v.weights.contains(name)) {
      result.net_weights.emplace(name, v.weights.at(name));
    }
  }
  result.prects = v.prects;
  // post_cts is an ordinary location: its view is built only when a breakpoint is armed there as the flow arrives.
  if (options.gui_post_cts && options.has_physical_clock_tree() && options.gui && final_handoff && !options.optimization_pending
      && options.gui->breakpoint_armed("post_cts")) {
    auto post_view = std::make_shared<View>(v);
    post_view->fp.rows = placement_rows;
    post_view->fp.blockages = placement_blockages;
    prepare_rows(tech, post_view->fp);
    post_view->fp.components.clear();
    make_arrays(*post_view, tech);
    auto post_scene = gui_scene(*post_view, tech, "post_cts", options);
    auto post_env = gui_map_environment(*post_view, tech, options, control);
    result.publish_exploration
        = [clock_view = std::move(post_view), scene = std::move(post_scene), clock_env = std::move(post_env)](const Result& accepted, const Options& settings) {
            const auto& lef = settings.technology().lef;
            const auto& design = clock_view->design;
            auto session = settings.gui;
            session->begin_phase(scene, design.node_x.data(), design.node_y.data(), design.node_x.size(), false);
            if (!settings.route_handoff) {
              session->set_legalizer(gui_legalizer(*clock_view, lef, settings));
            }
            gui::Stats stats;
            stats.hpwl_um = gui_hpwl_um(design, design.node_x.data(), design.node_y.data(), lef.dbu);
            const gui::Map_provider maps
                = [&](const std::string& k, const gui::Frame& f) { return gui_map(k, design, f.x.data(), f.y.data(), f.x.size(), *clock_env); };
            const auto timing = gui_timing_provider(clock_view.get(), &lef, &settings, &accepted, &design, design.node_x.data(), design.node_y.data(),
                                                    design.node_x.size(), clock_env.get());
            session->gate("post_cts", design.node_x.data(), design.node_y.data(), design.node_x.size(), stats, &maps, &timing);
            session->set_legalizer({});
          };
  }
  if ((options.capture_exploration_end || (options.repair_trials && options.repair_trials->started)) && options.gui && final_handoff
      && !options.optimization_pending) {
    // Capture at the terminal physical handoff. A speculative repair's capture
    // is destroyed with that result if the ordinary acceptance check rejects it.
    auto final = v;
    final.fp.rows = placement_rows;
    final.fp.blockages = placement_blockages;
    prepare_rows(tech, final.fp);
    final.fp.components.clear();
    make_arrays(final, tech);
    auto end_scene = gui_scene(final, tech, options.capture_exploration_end ? "placement_end" : "repair_result", options);
    auto end_env = gui_map_environment(final, tech, options, control);
    result.publish_exploration = [scene = std::move(end_scene), design = std::move(final.design), final_env = std::move(end_env),
                                  controls = std::move(final.ignored)](const Result& accepted, const Options& settings) {
      auto session = settings.gui;
      const auto& x = design.node_x;
      const auto& y = design.node_y;
      session->begin_phase(scene, x.data(), y.data(), x.size(), false);
      gui::Stats stats;
      stats.hpwl_um = gui_hpwl_um(design, x.data(), y.data(), scene->dbu_per_um);
      const gui::Map_provider maps
          = [&](const std::string& k, const gui::Frame& f) { return gui_map(k, design, f.x.data(), f.y.data(), f.x.size(), *final_env); };
      const gui::Timing_provider timing = [&](gui::Timing_query& q) {
        if (!settings.gui_evaluate || !accepted.graph || !accepted.parasitics) {
          return false;
        }
        const auto sta_start = std::chrono::steady_clock::now();
        auto feedback = prects_data_timing(settings.gui_evaluate({accepted.graph, accepted.parasitics, controls}), controls);
        q.rc_s = 0;  // This gate retains the accepted implementation's parasitics.
        q.sta_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - sta_start).count();
        return gui_timing_feedback(feedback, q, settings);
      };
      session->gate(scene->phase, x.data(), y.data(), x.size(), stats, &maps, &timing);
    };
  }
  if (options.retain_preroute_design && final_handoff) {
    auto snapshot = std::make_shared<Preroute_design>();
    snapshot->design = std::move(v.design);
    snapshot->pin_labels.reserve(v.pins.size());
    std::set<std::string> excluded_drivers;
    const auto exclusion_memories = memory_proxies(*result.graph, tech, options.liberty, options.legroute_options.route_layers);
    Resolver exclusion_resolver(tech, exclusion_memories, options.unknown_const_zero);
    const auto collect_exclusions = [&](const Node& node) {
      for (auto pin : node.out_sorted_pins()) {
        if (!gu::preroute_net_excluded(pin)) {
          continue;
        }
        for (int bit = 0; bit < std::max(1, gu::bits_of(pin)); ++bit) {
          const auto endpoint = exclusion_resolver.bit(pin, bit);
          if (endpoint.constant < 0) {
            excluded_drivers.insert(endpoint.label());
          }
        }
      }
    };
    collect_exclusions(result.graph->get_input_node());
    for (auto node : result.graph->body().nodes()) {
      collect_exclusions(node);
    }
    for (const auto& pin : v.pins) {
      snapshot->pin_labels.push_back(pin.label());
      const auto cell = v.cell.find(pin.instance);
      if (excluded_drivers.contains(snapshot->pin_labels.back())
          || (cell != v.cell.end() && v.cells.at(cell->second).node.attr(livehd::attrs::preroute_exclude).has())) {
        snapshot->dont_touch_pins.insert(snapshot->pin_labels.back());
      }
      if (cell != v.cell.end() && v.constant_masters.contains(v.cells.at(cell->second).macro)) {
        snapshot->tie_pins.insert(snapshot->pin_labels.back());
      }
    }
    if (options.satlegalize_route && (sat_report || terminal_report)) {
      const physical::Signal_metal_rules route_rules(tech, v.fp);
      std::vector<size_t> obstacles(v.fp.components.size());
      std::iota(obstacles.begin(), obstacles.end(), 0);
      std::map<std::string, size_t> component_index;
      for (size_t i = 0; i < v.fp.components.size(); ++i) {
        component_index.emplace(v.fp.components[i].name, i);
      }
      const auto& alignments = terminal_report ? terminal_report->alignments : sat_report->accepted;
      const auto retained = terminal_report ? alignments.size() : sat_retained;
      // The final frame is shared by every retained pair. Build its physical
      // access index once; per-net search budgets must not repeatedly pay for
      // copying the whole design and discovering all unrelated pin escapes.
      std::optional<physical::Routing_occupancy> route_occupancy;
      std::unique_ptr<Pin_escape_guard> pin_escapes;
      std::unique_ptr<Signal_router> router;
      std::map<std::set<std::string>, const physical::Net*> two_pin_nets;
      if (options.satlegalize_route_vias && retained) {
        route_occupancy.emplace(physical::routing_occupancy(tech, v.fp, v.fp.dbu));
        pin_escapes = std::make_unique<Pin_escape_guard>(tech, v.fp, *route_occupancy, 1024, std::function<void()>{}, tech_profile->route.access, &route_rules);
        router = std::make_unique<Signal_router>(tech, v.fp, *route_occupancy, route_rules, signal_route_profile(*tech_profile, tech), pin_escapes.get());
        for (const auto& net : v.fp.nets) {
          if (net.connections.size() == 2) {
            std::set<std::string> pins;
            for (const auto& connection : net.connections) {
              pins.insert(connection.instance + ":" + connection.pin);
            }
            two_pin_nets.emplace(std::move(pins), &net);
          }
        }
      }
      for (size_t i = 0; i < retained; ++i) {
        auto pair = alignments.at(i);
        pair.first = component_index.at(v.cells.at(pair.first).name);
        pair.second = component_index.at(v.cells.at(pair.second).name);
        const auto& a = v.fp.components.at(pair.first);
        const auto& b = v.fp.components.at(pair.second);
        physical::Shape witness;
        const std::set<std::string> endpoints{a.name + ":" + pair.first_pin, b.name + ":" + pair.second_pin};
        bool aligned = satlegalize_aligned(tech, v.fp, pair, a.place, b.place, obstacles, &witness, &route_rules, nullptr);
        if (!aligned && router) {
          const auto net = two_pin_nets.find(endpoints);
          if (net != two_pin_nets.end()) {
            const Signal_route_limits limits{1024, 256, Work_budget("SAT route probe", kSignalProbeWork)};
            const auto probe = router->probe_route(*net->second, {limits, {}, false, true});
            if (probe.routable && probe.corridor) {
              witness = *probe.corridor;
              aligned = true;
            }
          }
        }
        if (aligned) {
          snapshot->sat_routes.emplace(endpoints, witness);
        }
      }
    }
    result.preroute_design = std::move(snapshot);
  }
  if (options.clock_tree && options.clock_hold_area_um2 > 0 && !v.design.pin2node.empty() && control.route_capacity_h > 0 && control.route_capacity_v > 0) {
    dp::RudyOptions access;
    access.bins_x = std::max(1, route_grid_bins(control.auxiliary_bins, control.bins_x));
    access.bins_y = std::max(1, route_grid_bins(control.auxiliary_bins, control.bins_y));
    access.horizontal_capacity = control.route_capacity_h;
    access.vertical_capacity = control.route_capacity_v;
    access.cell_pin_capacity = control.route_cell_pin_capacity;
    access.pin_access = true;
    auto grid = std::make_shared<Satlegalize_route_grid>();
    const auto& bounds = v.design.layout;
    grid->bounds = {bounds.xl, bounds.yl, bounds.xh, bounds.yh};
    grid->bins_x = access.bins_x;
    grid->bins_y = access.bins_y;
    grid->pin_utilization = dp::rudy(v.design, access).pin_utilization;
    result.hold_pin_access = std::move(grid);
  }
  result.floorplan = std::move(v.fp);
  result.fp_resized_cells = fp_resized;
  result.fp_repair_edits = fp_repairs;
  if (pending_growth && !options.growth_remap(result, options, pressure_cells)) {
    throw *pending_growth;
  }
  notify_after_stage = !terminal_active;
  return result;
}
}  // namespace place_impl
}  // namespace livehd::placement
