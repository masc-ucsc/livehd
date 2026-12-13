// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "report.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>

#include "absl/container/flat_hash_map.h"
#include "attrs.hpp"
#include "critical_targets.hpp"
#include "hhds/attrs/srcid.hpp"
#include "node_util.hpp"
#include "pass/liberty/timing_model.hpp"
#include "physical_rank.hpp"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"

namespace livehd::timing::fast {
namespace {
struct Region_row {
  std::string module;
  int color = 0;
  size_t cells = 0;
  bool resynth = false;
  float arrival = -std::numeric_limits<float>::infinity();
  std::string critical_pin, critical_src;
};
}  // namespace

namespace {
// The report of one timed design: everything below reads only the engine, the binding and these.
struct Timed {
  const Engine* engine = nullptr;
  const Bound_graph* bound = nullptr;
  std::optional<float> wns, tns;
  std::vector<std::string> unsupported;                // the constraint reader's and the binding's
  const livehd::timing::Feedback* feedback = nullptr;  // the placed evaluation (physical_pins), else null
  // The module a cell belongs to (its region), with the color: false for a port cell.
  std::function<bool(uint32_t, const hhds::GraphIO*&, int&)> region;
};

std::string write_report(hhds::GraphLibrary& library, std::string_view top, const Report_inputs& inputs,
                         const std::shared_ptr<const physical::Parasitics>& placed, const Timed& timed);
std::string report_json_placed(hhds::GraphLibrary& library, std::string_view top, const Report_inputs& inputs,
                               const std::shared_ptr<const physical::Parasitics>& placed);

// Until pin positions are available, distribute the estimated total metal equally over the branches.
// Each branch is a pi section. The driver sees all of its metal and the timer adds Liberty pin loads.
Wire_model star_wire(const Netlist& netlist, const physical::Unplaced_wire& estimate) {
  const auto& types = netlist.types();
  const size_t C = types.corners();
  Wire_model wire;
  wire.net_cap_ff.assign(netlist.nets() * C, 0.f);
  wire.sink_delay_ps.assign(netlist.pins() * C, 0.f);
  wire.sink_slew_ps.assign(netlist.pins() * C, 0.f);
  // A partial cell LEF can calibrate Liberty's relative area units from masters common to both views.
  std::vector<double> scales;
  for (const auto& [name, footprint] : estimate.master_area_um2) {
    const auto master = types.find(name);
    if (master != no_index && types.type(master).area > 0) {
      scales.push_back(footprint / types.type(master).area);
    }
  }
  double area_scale = estimate.reference_liberty_area > 0 ? estimate.reference_area_um2 / estimate.reference_liberty_area : 0;
  if (!scales.empty()) {
    const auto mid = scales.begin() + scales.size() / 2;
    std::nth_element(scales.begin(), mid, scales.end());
    area_scale = *mid;
  }
  std::vector<double> area(types.types(), estimate.reference_area_um2);
  for (size_t i = 0; i < area.size(); ++i) {
    const auto& type = types.type(i);
    if (const auto master = estimate.master_area_um2.find(type.name); master != estimate.master_area_um2.end()) {
      area[i] = master->second;
    } else if (area_scale > 0 && type.area > 0) {
      area[i] = area_scale * type.area;
    } else if (estimate.length_source == "node_scaled_footprints") {
      // Without area ratios, count one inverter footprint per logic input. A master/slave flop
      // has at least two cross-coupled inverter pairs.
      size_t inputs = 0;
      for (uint32_t local = 0; local < type.pin_count; ++local) {
        inputs += types.pin(i, local).direction == Direction::input;
      }
      area[i] *= std::max<size_t>(type.sequential ? 4 : 1, inputs);
    }
  }
  std::vector<uint32_t> counted(netlist.cells(), no_index);
  for (uint32_t net = 0; net < netlist.nets(); ++net) {
    const auto sinks = netlist.sinks_of(net);
    const auto driver = netlist.driver_of(net);
    if (sinks.empty() || driver == no_index) {
      continue;
    }
    const auto driver_cell = netlist.cell_of(driver);
    size_t cells = 0, ports = 0;
    double footprint = 0;
    const auto count = [&](uint32_t cell) {
      if (counted[cell] == net) {
        return;
      }
      counted[cell] = net;
      const auto type = netlist.type_of(cell);
      if (type == Cell_types::input_port_type || type == Cell_types::output_port_type) {
        ++ports;
      } else {
        ++cells;
        footprint += area[type];
      }
    };
    count(driver_cell);
    for (const auto sink : sinks) {
      count(netlist.cell_of(sink));
    }
    const double length = estimate.length(sinks.size(), physical::endpoint_footprint(footprint, cells, ports, estimate.reference_area_um2));
    const float wire_cap = length * estimate.cap_ff_um;
    const auto branch = physical::estimated_branch(length, sinks.size(), estimate.res_ohm_um, estimate.cap_ff_um);
    for (size_t k = 0; k < C; ++k) {
      wire.net_cap_ff[net * C + k] = wire_cap;
      for (const auto sink : sinks) {
        const auto type = netlist.type_of(netlist.cell_of(sink));
        const auto local = netlist.local_of(sink);
        const double pin_cap = std::max(types.pin_cap(type, local, k, 0), types.pin_cap(type, local, k, 1));
        const float delay = (branch.resistance_ohm / 1000) * (pin_cap + branch.half_cap_ff);
        wire.sink_delay_ps[static_cast<size_t>(sink) * C + k] = delay;
        wire.sink_slew_ps[static_cast<size_t>(sink) * C + k] = delay;
      }
    }
  }
  return wire;
}
std::string pin_label(const Bound_graph& bound, uint32_t pin) {
  const auto& netlist = *bound.netlist;
  const auto cell = netlist.cell_of(pin);
  if (bound.cell_node[cell].is_invalid()) {
    for (const auto& port : netlist.ports()) {
      if (port.cell == cell) {
        return port.name;
      }
    }
    return "?";
  }
  return std::format("{}:{}", bound.name(cell), netlist.pin_type(pin).name);
}

void write_setup_path(rapidjson::Writer<rapidjson::StringBuffer>& w, const Engine& engine, const Bound_graph& bound, uint32_t endpoint, double unit_div) {
  const auto& netlist = *bound.netlist;
  const auto& types = netlist.types();
  w.StartArray();
  float previous = 0;
  for (const auto& point : engine.worst_path(endpoint)) {
    w.StartObject();
    w.Key("pin");
    w.String(pin_label(bound, point.pin).c_str());
    w.Key("at");
    w.Double(point.arrival_ps / unit_div);
    w.Key("delay");
    w.Double((point.arrival_ps - previous) / unit_div);
    w.Key("dir");
    w.String(point.transition == 0 ? "rise" : "fall");
    if (const auto cell = netlist.cell_of(point.pin); !bound.cell_node[cell].is_invalid()) {
      w.Key("cell");
      w.String(types.type(netlist.type_of(cell)).name.c_str());
    }
    w.EndObject();
    previous = point.arrival_ps;
  }
  w.EndArray();
}

// Setup evidence for the GUI. Walk all checks for coverage, then trace only the worst path.
void write_setup_summary(rapidjson::Writer<rapidjson::StringBuffer>& w, const Engine& engine, const Bound_graph& bound, double unit_div) {
  const auto& constraints = engine.constraints();
  const auto period = constraints.single_full_cycle_period();
  uint32_t worst_endpoint = no_index;
  float worst_slack = std::numeric_limits<float>::infinity();
  bool unbound_capture = false;
  for (const auto pin : engine.endpoint_pins()) {
    const auto setup = engine.endpoint_setup_slack(pin);
    if (!std::isfinite(setup)) {
      continue;
    }
    if (setup < worst_slack) {
      worst_endpoint = pin;
      worst_slack = setup;
    }
    if (period && !unbound_capture) {
      unbound_capture = engine.endpoint_clock(pin) != constraints.clocks.front().name;
    }
  }
  const double minimum_period = period ? double(*period) - worst_slack : 0;
  w.StartObject();
  w.Key("engine");
  w.String("fast");
  w.Key("clock_periods_ps");
  w.StartObject();
  for (const auto& clock : constraints.clocks) {
    w.Key(clock.name.c_str());
    w.Double(clock.period_ps);
  }
  w.EndObject();
  w.Key("frequency_mhz");
  if (period && worst_endpoint != no_index && !unbound_capture && minimum_period > 0) {
    w.Double(1e6 / minimum_period);
  } else {
    w.Null();
  }
  w.Key("frequency_status");
  w.String(worst_endpoint == no_index      ? "no_constrained_endpoints"
           : constraints.clocks.size() > 1 ? "multiple_clocks"
           : !period                       ? "unverified_period_dependence"
           : unbound_capture               ? "unbound_capture_clock"
           : minimum_period <= 0           ? "nonpositive_period"
                                           : "available");
  if (worst_endpoint != no_index) {
    w.Key("worst_setup");
    w.StartObject();
    w.Key("endpoint");
    w.String(pin_label(bound, worst_endpoint).c_str());
    w.Key("slack_ps");
    w.Double(worst_slack);
    w.Key("path");
    if (engine.endpoint_path_covers_worst(worst_endpoint)) {
      write_setup_path(w, engine, bound, worst_endpoint, unit_div);
    } else {
      w.Null();
    }
    w.EndObject();
  }
  w.EndObject();
}

}  // namespace

std::string setup_summary_json(const Engine& engine, const Bound_graph& bound) {
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  write_setup_summary(writer, engine, bound, 1.0);
  return buffer.GetString();
}

struct Synth_timing::State {
  explicit State(Cell_types cell_types) : types(std::move(cell_types)) {}
  Cell_types types;  // the netlist points at it
  Bound_graph bound;
  Constraints constraints;
  Options options;
  physical::Unplaced_wire wire;
  uint32_t virtual_input_type = no_index;  // Report_inputs::virtual_input_buffer; no_index: inputs drive directly
  uint32_t virtual_input_fanout = 16;
  std::vector<uint32_t> virtual_input_strengths;
  std::vector<std::string> unsupported;
  std::unique_ptr<Engine> engine;
};

Synth_timing::Synth_timing(hhds::Graph& top, const Report_inputs& inputs, Fanout_binding* fanout) {
  const auto liberty = liberty::timing::parse(inputs.liberty_text);
  std::optional<liberty::timing::Library> hold;
  if (!inputs.hold_liberty_text.empty()) {
    hold.emplace(liberty::timing::parse(inputs.hold_liberty_text));
  }
  const std::array<const liberty::timing::Library*, 2> libraries{&liberty, hold ? &*hold : nullptr};
  const std::array<std::string, 2> corner_names{inputs.corner_name.empty() ? "corner0" : inputs.corner_name, inputs.hold_corner_name};
  const size_t corners = hold ? 2 : 1;
  state_ = std::make_unique<State>(Cell_types::build(std::span(libraries).first(corners), std::span(corner_names).first(corners)));
  auto& s = *state_;
  const Sdc_units units{liberty.time_unit_ps, liberty.capacitance_unit_ff};
  s.bound = bind_hier(top, s.types, nullptr, fanout);
  const Bound_names names(s.bound);
  s.constraints = read_constraints(inputs.sdc_text, units, *s.bound.netlist, &names);
  complete_constraints(s.constraints, *s.bound.netlist, inputs.sdc_text.empty(), true, Physical_ranker::Options{}.default_period_ps, inputs.io_load_ff);
  if (inputs.physical_clock_tree) {
    for (auto& clock : s.constraints.clocks) {
      clock.propagated = true;
    }
  }
  s.unsupported = s.constraints.unsupported;
  s.unsupported.insert(s.unsupported.end(), s.bound.unsupported.begin(), s.bound.unsupported.end());
  s.options.setup_corners = 1;
  s.options.critical_targets = inputs.critical_targets;
  s.wire = inputs.wire;
  if (!inputs.virtual_input_buffer.empty() && inputs.virtual_input_fanout >= 2) {
    s.virtual_input_type = s.types.find(inputs.virtual_input_buffer);
    s.virtual_input_fanout = inputs.virtual_input_fanout;
    for (const auto& name : inputs.virtual_input_strengths) {
      if (const auto type = s.types.find(name); type != no_index) {
        s.virtual_input_strengths.push_back(type);
      }
    }
  }
  evaluate();
}

Synth_timing::~Synth_timing() = default;

void Synth_timing::evaluate() {
  auto& s = *state_;
  s.engine.reset();  // the engine of the netlist before the edits
  s.bound.netlist->commit_edits();
  s.engine = std::make_unique<Engine>(*s.bound.netlist, s.constraints, s.options);
  Wire_model wire;
  if (s.wire.active()) {
    wire = star_wire(*s.bound.netlist, s.wire);
  }
  // The primary inputs' fanout is a virtual buffer tree until it is realized: each input net is timed as that tree
  // (the engine leaves a net direct while its loads fit one driver).
  if (s.virtual_input_type != no_index) {
    const auto& netlist = *s.bound.netlist;
    for (uint32_t net = 0; net < netlist.nets(); ++net) {
      const auto driver = netlist.driver_of(net);
      if (driver == no_index || netlist.type_of(netlist.cell_of(driver)) != Cell_types::input_port_type) {
        continue;
      }
      if (wire.net_virtual.empty()) {
        wire.net_virtual.assign(netlist.nets(), Wire_model::Virtual_tree{});
        wire.virtual_strengths = s.virtual_input_strengths;
      }
      wire.net_virtual[net] = {s.virtual_input_type, s.virtual_input_fanout, true};
    }
  }
  if (s.wire.active() || !wire.net_virtual.empty()) {
    s.engine->set_wire(std::move(wire));
  }
  s.engine->evaluate();
}

Engine& Synth_timing::engine() { return *state_->engine; }
const Bound_graph& Synth_timing::bound() const { return state_->bound; }
const std::vector<std::string>& Synth_timing::unsupported() const { return state_->unsupported; }

std::string report_json(hhds::GraphLibrary& library, std::string_view top, const Report_inputs& inputs,
                        const std::shared_ptr<const physical::Parasitics>& placed) {
  const auto io = library.find_io(top);
  if (!io || !io->get_graph()) {
    throw std::runtime_error(std::format("timing report: no module {}", top));
  }
  if (placed) {
    return report_json_placed(library, top, inputs, placed);
  }
  // Synthesis: the mapped hierarchy is timed in place. The hierarchical traversal binds every cell occurrence to the
  // numeric netlist (no flattened copy), the wire estimate goes straight into the engine's per-net arrays, and the
  // design is evaluated once.
  Synth_timing session(*io->get_graph(), inputs);
  const auto& engine = session.engine();
  const auto& bound = session.bound();
  Timed timed;
  timed.unsupported = session.unsupported();
  const auto& report = engine.report();
  if (report.endpoints != 0 && std::isfinite(report.wns_ps)) {
    timed.wns = report.wns_ps;
    timed.tns = report.tns_ps;
  }
  timed.engine = &engine;
  timed.bound = &bound;
  timed.region = [&](uint32_t cell, const hhds::GraphIO*& def, int& color) {
    const auto& node = bound.cell_node[cell];
    if (node.is_invalid()) {
      return false;
    }
    def = node.get_graph()->get_io().get();
    color = bound.cell_color[cell];
    return def != nullptr;
  };
  return write_report(library, top, inputs, nullptr, timed);
}

namespace {
// The placed design: the placer's RC is named by pin labels, which the Physical_ranker maps to the bound netlist.
std::string report_json_placed(hhds::GraphLibrary& library, std::string_view top, const Report_inputs& inputs,
                               const std::shared_ptr<const physical::Parasitics>& placed) {
  const auto graph = library.find_io(top)->get_graph();
  Physical_ranker::Options options;
  options.liberty_texts.push_back(inputs.liberty_text);
  options.corner_names.push_back(inputs.corner_name);
  if (!inputs.hold_liberty_text.empty()) {
    options.liberty_texts.push_back(inputs.hold_liberty_text);
    options.corner_names.push_back(inputs.hold_corner_name);
  }
  options.engine.setup_corners = 1;
  options.engine.critical_targets = inputs.critical_targets;
  options.sdc_text = inputs.sdc_text;
  options.default_constraints = true;
  options.propagate_clocks = inputs.physical_clock_tree;
  options.output_load_ff = inputs.io_load_ff;
  Physical_ranker ranker(std::move(options));
  // Buffers the placement still holds virtual are timed as the trees their realization is expected to build, like
  // the placement's own timing did: the report is the estimate of the realized design, not a direct drive of every load.
  if (placed->has_virtual_buffers()) {
    ranker.use_virtual_model(*placed);
  }
  if (inputs.si_couplings) {
    ranker.set_si(inputs.si_couplings, inputs.si);
  }
  // The placement's timing cuts (pins the placed flow does not time through) apply to its report too.
  const auto feedback = ranker.evaluate(graph, placed, placed->timing_cuts);
  Timed timed;
  timed.engine = ranker.engine();
  timed.bound = ranker.bound();
  timed.wns = feedback.wns ? std::optional<float>(static_cast<float>(*feedback.wns)) : std::nullopt;
  timed.tns = feedback.tns ? std::optional<float>(static_cast<float>(*feedback.tns)) : std::nullopt;
  timed.unsupported = ranker.unsupported();
  timed.feedback = &feedback;
  const auto* bound = ranker.bound();
  timed.region = [&](uint32_t cell, const hhds::GraphIO*& def, int& color) {
    const auto& node = bound->cell_node[cell];
    if (node.is_invalid()) {
      return false;
    }
    def = node.get_graph()->get_io().get();
    color = bound->hierarchical() ? bound->cell_color[cell] : 0;
    return def != nullptr;
  };
  return write_report(library, top, inputs, placed, timed);
}

std::string write_report(hhds::GraphLibrary& library, std::string_view top, const Report_inputs& inputs,
                         const std::shared_ptr<const physical::Parasitics>& placed, const Timed& timed) {
  (void)library;
  const auto& engine = *timed.engine;
  const auto& bound = *timed.bound;
  const auto& netlist = *bound.netlist;
  const auto& types = netlist.types();
  // All time fields in the report use the same unit. Unlabeled Liberty scales
  // are normalized to ps so readers can interpret them without the library.
  const double unit_div = inputs.time_unit_ps == 1e6 || inputs.time_unit_ps == 1e3 ? inputs.time_unit_ps : 1.0;
  const auto unit_name = unit_div == 1e6 ? "us" : unit_div == 1e3 ? "ns" : "ps";

  const auto label = [&](uint32_t pin) { return pin_label(bound, pin); };
  const auto src_of = [&](uint32_t pin) -> std::string {
    const auto cell = netlist.cell_of(pin);
    if (bound.cell_node[cell].is_invalid()) {
      return {};
    }
    const auto a = bound.cell_node[cell].attr(hhds::attrs::srcid);
    if (!a.has() || a.get() == 0) {
      return {};
    }
    const auto span = bound.cell_node[cell].get_graph()->source_locator().resolve_spans(static_cast<hhds::SourceId>(a.get())).primary;
    return span.is_null() ? std::string{} : std::format("{}:{}", span.file, span.start_line.value_or(0));
  };
  const auto worst_arrival = [&](uint32_t pin) {
    float worst = -std::numeric_limits<float>::infinity();
    for (size_t k = 0; k < engine.corners(); ++k) {
      for (unsigned t = 0; t < 2; ++t) {
        worst = std::max(worst, engine.arrival(pin, k, t));
      }
    }
    return worst;
  };

  // Endpoints by arrival.
  std::vector<std::pair<float, uint32_t>> ends;
  for (const auto pin : engine.endpoint_pins()) {
    if (const auto a = worst_arrival(pin); std::isfinite(a)) {
      ends.emplace_back(a, pin);
    }
  }
  std::sort(ends.begin(), ends.end(), [](const auto& a, const auto& b) { return a.first != b.first ? a.first > b.first : a.second < b.second; });

  // Region rows: the module each cell belongs to.
  std::map<std::string, Region_row> rows;
  absl::flat_hash_map<const hhds::GraphIO*, Region_row*> row_of_def;
  const auto region_of = [&](uint32_t cell) -> Region_row* {
    const hhds::GraphIO* def = nullptr;
    int color = 0;
    if (!timed.region(cell, def, color)) {
      return nullptr;
    }
    if (const auto it = row_of_def.find(def); it != row_of_def.end()) {
      return it->second;
    }
    auto& row = rows[std::string(def->get_name())];
    if (row.module.empty()) {
      row.module = def->get_name();
      row.color = color;
      row.resynth = def->get_graph() && def->get_graph()->get_input_node().attr(livehd::attrs::resynth).has();
    }
    row_of_def.emplace(def, &row);
    return &row;
  };
  double area = 0;
  for (uint32_t cell = 0; cell < netlist.cells(); ++cell) {
    if (bound.cell_node[cell].is_invalid()) {
      continue;
    }
    area += types.type(netlist.type_of(cell)).area;
    if (auto* row = region_of(cell)) {
      ++row->cells;
    }
  }
  for (const auto& [arrival, pin] : ends) {
    if (auto* row = region_of(netlist.cell_of(pin)); row && arrival > row->arrival) {
      row->arrival = arrival;
      row->critical_pin = label(pin);
      row->critical_src = src_of(pin);
    }
  }

  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> w(buffer);
  w.StartObject();
  w.Key("schema_version");
  w.Int(1);
  w.Key("kind");
  w.String("sta");
  w.Key("engine");
  w.String("fast");
  w.Key("time_unit");
  w.String(unit_name);
  w.Key("designs");
  w.StartArray();
  w.StartObject();
  w.Key("module");
  w.String(std::string(top).c_str());
  w.Key("area");
  w.Double(area);
  w.Key("cells");
  w.Uint64(bound.mapped_cells);
  w.Key("opaque_logic_nodes");
  w.Uint64(bound.opaque_cells);
  w.Key("native_state_nodes");
  w.Uint64(bound.unmapped_nodes + bound.memory_nodes);
  w.Key("constraints_complete");
  w.Bool(engine.constraints().unsupported.empty());
  const auto& unsupported = timed.unsupported;
  w.Key("timing_cells_complete");
  w.Bool(unsupported.empty() && engine.report().unsupported.empty());
  const auto delay_of = [&](float ps) { return static_cast<double>(ps) / unit_div; };
  const auto& constraints = engine.constraints();
  const bool propagated = std::ranges::any_of(constraints.clocks, [](const Clock& clock) { return clock.propagated; });
  if (propagated) {
    const auto& derates = engine.constraints().clock_derates;
    w.Key("clock_delay_derates");
    w.StartObject();
    w.Key("early_cell");
    w.Double(derates.cell[0]);
    w.Key("late_cell");
    w.Double(derates.cell[1]);
    w.Key("early_net");
    w.Double(derates.net[0]);
    w.Key("late_net");
    w.Double(derates.net[1]);
    w.EndObject();
    w.Key("propagated_clock_sinks");
    w.StartArray();
    for (auto pin : netlist.order()) {
      if (!engine.propagated_clock_sink(pin)) {
        continue;
      }
      for (size_t k = 0; k < engine.corners(); ++k) {
        w.StartObject();
        w.Key("pin");
        w.String(label(pin).c_str());
        w.Key("clock");
        w.String(engine.clock_at(pin).name.c_str());
        w.Key("corner");
        w.String(types.corner_name(k).c_str());
        for (const auto& [key, early] : {
                 std::pair{"early",  true},
                 std::pair{ "late", false}
        }) {
          w.Key(key);
          w.StartObject();
          for (unsigned t = 0; t < 2; ++t) {
            const auto edge = engine.clock_edge(pin, k, t, early);
            w.Key(t == 0 ? "rise" : "fall");
            w.StartObject();
            w.Key("source_edge");
            w.String((t == 0) != edge.inverted ? "rise" : "fall");
            w.Key("arrival");
            w.Double(delay_of(edge.arrival));
            w.Key("slew");
            w.Double(delay_of(edge.slew));
            w.EndObject();
          }
          w.EndObject();
        }
        w.EndObject();
      }
    }
    w.EndArray();
  }
  if (propagated) {
    w.Key("endpoint_slacks");
    w.StartArray();
    for (const auto pin : engine.endpoint_pins()) {
      const auto setup = engine.endpoint_setup_slack(pin);
      const auto hold = engine.hold_slack(pin);
      if (!std::isfinite(setup) && !std::isfinite(hold)) {
        continue;
      }
      w.StartObject();
      w.Key("pin");
      w.String(label(pin).c_str());
      if (std::isfinite(setup)) {
        w.Key("setup");
        w.Double(delay_of(setup));
      }
      if (std::isfinite(hold)) {
        w.Key("hold");
        w.Double(delay_of(hold));
      }
      w.EndObject();
    }
    w.EndArray();
  }
  if (placed || propagated || !constraints.clocks.empty()) {
    w.Key("setup_summary");
    write_setup_summary(w, engine, bound, unit_div);
  }
  w.Key("max_delay");
  w.Double(ends.empty() ? 0.0 : delay_of(ends.front().first));
  if (timed.wns) {
    w.Key("wns");
    w.Double(delay_of(*timed.wns));
  }
  if (timed.tns) {
    w.Key("tns");
    w.Double(delay_of(*timed.tns));
  }
  if (!ends.empty()) {
    w.Key("critical_pin");
    w.String(label(ends.front().second).c_str());
    w.Key("critical_src");
    w.String(src_of(ends.front().second).c_str());
    w.Key("path");
    write_setup_path(w, engine, bound, ends.front().second, unit_div);
  }
  w.Key("endpoints");
  w.StartArray();
  for (size_t i = 0; i < ends.size() && i < 10; ++i) {
    w.StartObject();
    w.Key("pin");
    w.String(label(ends[i].second).c_str());
    w.Key("delay");
    w.Double(delay_of(ends[i].first));
    w.Key("src");
    w.String(src_of(ends[i].second).c_str());
    w.EndObject();
  }
  w.EndArray();
  w.Key("colors");
  w.StartArray();
  for (const auto& [name, row] : rows) {
    w.StartObject();
    w.Key("module");
    w.String(row.module.c_str());
    w.Key("color");
    w.Int(row.color);
    w.Key("cells");
    w.Uint64(row.cells);
    w.Key("resynth");
    w.Int(row.resynth ? 1 : 0);
    if (std::isfinite(row.arrival)) {
      w.Key("max_arrival");
      w.Double(delay_of(row.arrival));
      w.Key("critical_pin");
      w.String(row.critical_pin.c_str());
      w.Key("critical_src");
      w.String(row.critical_src.c_str());
    }
    w.EndObject();
  }
  w.EndArray();
  if (inputs.critical_targets) {
    const auto targets = timed.feedback && timed.feedback->critical_targets
                             ? timed.feedback->critical_targets
                             : std::make_shared<const Critical_targets>(select_critical_targets(*timed.engine, *timed.bound, *inputs.critical_targets));
    if (targets->relations() == 0) {
      throw std::runtime_error("synth.timing.targets found no supported setup timing relations");
    }
    w.Key("critical_targets");
    w.StartObject();
    w.Key("window_percent");
    w.Double(inputs.critical_targets->window_percent);
    w.Key("max_cell_percent");
    w.Double(inputs.critical_targets->max_cell_percent);
    w.Key("population");
    w.Uint64(targets->population());
    w.Key("candidates");
    w.Uint64(targets->candidates());
    w.Key("selected");
    w.Uint64(targets->cells().size());
    w.Key("relations");
    w.Uint64(targets->relations());
    w.Key("arc_states");
    w.Uint64(timed.engine->critical_arc_states());
    w.Key("scratch_bytes");
    w.Uint64(timed.engine->critical_scratch_bytes());
    w.Key("approximate");
    w.Bool(targets->approximate());
    w.EndObject();
  }
  if (!placed && !inputs.wire.length_source.empty()) {
    w.Key("parasitics");
    w.StartObject();
    w.Key("model");
    w.String(inputs.wire.length_source.c_str());
    w.Key("rc_source");
    w.String(inputs.wire.rc_source.c_str());
    w.Key("approximate");
    w.Bool(true);
    w.Key("reference_area_um2");
    w.Double(inputs.wire.reference_area_um2);
    w.Key("resistance_ohm_um");
    w.Double(inputs.wire.res_ohm_um);
    w.Key("capacitance_ff_um");
    w.Double(inputs.wire.cap_ff_um);
    w.EndObject();
  }
  if (!placed && !inputs.virtual_input_buffer.empty()) {
    // The primary inputs' fanout is not realized: these figures time it as the trees its realization builds.
    w.Key("virtual_buffers");
    w.StartObject();
    w.Key("estimate");
    w.Bool(true);
    w.Key("primary_inputs");
    w.Bool(true);
    w.Key("buffer");
    w.String(inputs.virtual_input_buffer.c_str());
    w.Key("fanout");
    w.Uint64(inputs.virtual_input_fanout);
    w.Key("timed_as_trees");
    w.Uint64(timed.engine->virtual_tree_nets());
    w.EndObject();
  }
  if (placed && timed.feedback) {
    const auto& feedback = *timed.feedback;
    // The placed design: the RC it was timed with and every physical pin's timing, in time_unit_ps units.
    w.Key("parasitics");
    w.StartObject();
    w.Key("model");
    w.String(inputs.parasitic_model.c_str());
    w.Key("identity");
    w.String(placed->identity.c_str());
    w.Key("approximate");
    w.Bool(placed->approximate);
    w.Key("nets");
    w.Uint64(placed->nets.size());
    w.EndObject();
    if (placed->has_virtual_buffers()) {
      // Realization pending: these figures estimate the design after its buffers are built.
      w.Key("virtual_buffers");
      w.StartObject();
      w.Key("estimate");
      w.Bool(true);
      w.Key("roots");
      w.Uint64(placed->virtual_roots.size());
      w.Key("all_data_nets");
      w.Bool(!placed->virtual_default.master.empty());
      w.Key("timed_as_trees");
      w.Uint64(engine.virtual_tree_nets());
      w.EndObject();
    }
    if (bound.memory_nodes != 0) {
      w.Key("memory_timing_model");
      w.String("clock_boundary_zero_internal_delay");
    }
    w.Key("time_unit_ps");
    w.Double(unit_div);
    const double scale = feedback.time_unit_ps / unit_div;
    const auto pin_json = [&](std::string_view name, const livehd::timing::Feedback::Pin& pin) {
      w.StartObject();
      w.Key("pin");
      w.String(name.data(), static_cast<rapidjson::SizeType>(name.size()));
      for (const auto& [key, value] : {
               std::pair{   "arrival",    pin.arrival},
               std::pair{  "required",   pin.required},
               std::pair{     "slack",      pin.slack},
               std::pair{"hold_slack", pin.hold_slack},
               std::pair{      "slew",       pin.slew}
      }) {
        if (value && std::isfinite(*value)) {
          w.Key(key);
          w.Double(*value * scale);
        }
      }
      for (const auto& [key, value] : {
               std::pair{       "load_ff",        pin.load_ff},
               std::pair{"capacitance_ff", pin.capacitance_ff}
      }) {
        if (value && std::isfinite(*value)) {
          w.Key(key);
          w.Double(*value);
        }
      }
      if (pin.violations) {
        w.Key("violations");
        w.Uint(pin.violations);
        if (std::isfinite(pin.electrical_excess)) {
          w.Key("electrical_excess");
          w.Double(pin.electrical_excess);
        }
      }
      w.Key("clock");
      w.Bool(pin.clock);
      w.EndObject();
    };
    w.Key("physical_pins");
    w.StartArray();
    feedback.for_each_pin(pin_json);
    w.EndArray();
  }
  w.Key("unsupported");
  w.StartArray();
  for (const auto& u : unsupported) {
    w.String(u.c_str());
  }
  for (const auto& u : engine.report().unsupported) {
    w.String(u.c_str());
  }
  w.EndArray();
  w.EndObject();
  w.EndArray();
  w.EndObject();
  return buffer.GetString();
}
}  // namespace

}  // namespace livehd::timing::fast
