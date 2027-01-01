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
#include <utility>

#include "absl/container/flat_hash_map.h"
#include "attrs.hpp"
#include "critical_targets.hpp"
#include "hhds/attrs/srcid.hpp"
#include "logic_depth.hpp"
#include "node_util.hpp"
#include "pass/liberty/timing_model.hpp"
#include "physical_rank.hpp"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "tree_plan.hpp"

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
  Clock_reaches reach;  // shortest setup periods at the report's wire model
};

std::string write_report(hhds::GraphLibrary& library, std::string_view top, const Report_inputs& inputs,
                         const std::shared_ptr<const physical::Parasitics>& placed, const Timed& timed);
std::string report_json_placed(hhds::GraphLibrary& library, std::string_view top, const Report_inputs& inputs,
                               const std::shared_ptr<const physical::Parasitics>& placed);

}  // namespace

// Until pin positions are available, a net is one estimated length. The timer adds Liberty pin loads, which follow the
// size of the cells.
namespace {
constexpr float kNowhere = std::numeric_limits<float>::quiet_NaN();

// Where the cells and ports of a netlist are.
std::vector<physical::Place> cell_places(const Bound_graph& bound, const physical::Places& places) {
  const auto& netlist = *bound.netlist;
  std::vector<physical::Place> result(netlist.cells(), {kNowhere, kNowhere});
  for (uint32_t cell = 0; cell < netlist.cells(); ++cell) {
    if (bound.cell_node[cell].is_valid()) {
      if (const auto at = places.cells.find(std::string(bound.name(cell))); at != places.cells.end()) {
        result[cell] = at->second;
      }
    }
  }
  for (const auto& port : netlist.ports()) {
    if (const auto at = places.ports.find(port.name); at != places.ports.end()) {
      result[port.cell] = at->second;
    }
  }
  return result;
}
}  // namespace

Star_estimate::Star_estimate(const Netlist& netlist, const physical::Unplaced_wire& wire, std::span<const uint32_t> context,
                             std::span<const physical::Place> places, std::span<const uint8_t> retired)
    : places_(places.begin(), places.end()) {
  auto estimate = std::make_shared<physical::Unplaced_wire>(wire);
  const auto& types = netlist.types();
  // A partial cell LEF can calibrate Liberty's relative area units from masters common to both views.
  std::vector<double> scales;
  for (const auto& [name, footprint] : wire.master_area_um2) {
    const auto master = types.find(name);
    if (master != no_index && types.type(master).area > 0) {
      scales.push_back(footprint / types.type(master).area);
    }
  }
  double area_scale = wire.reference_liberty_area > 0 ? wire.reference_area_um2 / wire.reference_liberty_area : 0;
  if (!scales.empty()) {
    const auto mid = scales.begin() + scales.size() / 2;
    std::nth_element(scales.begin(), mid, scales.end());
    area_scale = *mid;
  }
  area_.assign(types.types(), wire.reference_area_um2);
  far_.resize(types.types());
  for (size_t i = 0; i < area_.size(); ++i) {
    const auto& type = types.type(i);
    far_[i] = i == Cell_types::input_port_type || i == Cell_types::output_port_type || type.memory || wire.macros.contains(type.name);
    if (const auto master = wire.master_area_um2.find(type.name); master != wire.master_area_um2.end()) {
      area_[i] = master->second;
    } else if (area_scale > 0 && type.area > 0) {
      area_[i] = area_scale * type.area;
    } else if (wire.length_source == "node_scaled_footprints" || wire.length_source == "liberty_footprints") {
      // Without area ratios, count one inverter footprint per logic input. A master/slave flop
      // has at least two cross-coupled inverter pairs.
      size_t inputs = 0;
      for (uint32_t local = 0; local < type.pin_count; ++local) {
        inputs += types.pin(i, local).direction == Direction::input;
      }
      area_[i] *= std::max<size_t>(type.sequential ? 4 : 1, inputs);
    }
  }
  if (wire.color) {
    context_.assign(netlist.cells(), 0);
    std::copy_n(context.begin(), std::min(context.size(), context_.size()), context_.begin());
    const size_t colors = context_.empty() ? 0 : *std::ranges::max_element(context_) + 1;
    color_stamp_.resize(colors);
    if (!wire.regions || wire.regions->colors.size() < colors) {
      physical::Region_areas areas;
      areas.colors.assign(colors, 0);
      size_t cells = 0;
      for (uint32_t cell = 0; cell < netlist.cells(); ++cell) {
        if (cell < retired.size() && retired[cell]) {
          continue;
        }
        const auto type = netlist.type_of(cell);
        if (type != Cell_types::input_port_type && type != Cell_types::output_port_type) {
          areas.design += area_[type];
          if (!types.type(type).memory && !wire.macros.contains(types.type(type).name)) {
            ++cells;
            areas.cells += area_[type];
            areas.colors[context_[cell]] += area_[type];
          }
        }
      }
      areas.cell = cells ? areas.cells / cells : wire.reference_area_um2;
      estimate->regions = std::make_shared<const physical::Region_areas>(std::move(areas));
    }
  } else {
    estimate->regions.reset();
  }
  estimate_ = std::move(estimate);
}

void Star_estimate::inherit_color(uint32_t cell, uint32_t original) {
  if (!places_.empty()) {
    if (cell >= places_.size()) {
      places_.resize(cell + 1, {kNowhere, kNowhere});
    }
    places_[cell] = places_.at(original);
  }
  if (!estimate_->color) {
    return;
  }
  if (cell >= context_.size()) {
    context_.resize(cell + 1);
  }
  // Rollback can reuse this index in a different color.
  context_[cell] = context_.at(original);
}

Star_estimate::Metal Star_estimate::metal(const Netlist& netlist, uint32_t driver, std::span<const uint32_t> sinks) {
  Metal result;
  region_ = {};
  if (netlist.has_wire_spans() && places_.empty()) {
    const auto from = netlist.wire_span(netlist.cell_of(driver));
    result.behind_um = from.behind_um;
    result.repeated = from.repeater;
    reached_.clear();
    for (const auto sink : sinks) {
      if (const double front = netlist.wire_span(netlist.cell_of(sink)).front_um; front > 0) {
        result.front_um += front;
      } else if (!(from.repeater && far(netlist, sink))) {
        reached_.push_back(sink);
      }
    }
    sinks = reached_;
  }
  result.readers = sinks.size();
  result.tree_um = sinks.empty() ? 0 : tree_length(netlist, driver, sinks);
  if (result.repeated || result.total() > result.tree_um) {
    region_ = {};
  }
  return result;
}

double Star_estimate::way(const Netlist& netlist, const Metal& metal, uint32_t sink) const {
  if (const double front = netlist.wire_span(netlist.cell_of(sink)).front_um; front > 0) {
    return metal.behind_um + front;
  }
  return metal.behind_um + (metal.repeated && far(netlist, sink) ? 0 : metal.tree_um / estimate_->sharing.ways(metal.readers));
}

double Star_estimate::tree_length(const Netlist& netlist, uint32_t driver, std::span<const uint32_t> sinks) {
  if (!places_.empty()) {
    // A cell without a place goes next to the others.
    float xl = std::numeric_limits<float>::max(), yl = xl, xh = -xl, yh = -xl;
    size_t pins = 0;
    const auto reach = [&](uint32_t pin) {
      const auto cell = netlist.cell_of(pin);
      if (cell < places_.size() && !std::isnan(places_[cell].x)) {
        const auto [x, y] = places_[cell];
        xl = std::min(xl, x);
        xh = std::max(xh, x);
        yl = std::min(yl, y);
        yh = std::max(yh, y);
        ++pins;
      }
    };
    reach(driver);
    std::ranges::for_each(sinks, reach);
    if (pins > 1) {
      return estimate_->metal_um(physical::box_wire_length(pins, double(xh) - xl + yh - yl), sinks.size());
    }
  }
  size_t cells = 0, ports = 0, colors = 0;
  double footprint = 0;
  double area = 0;
  // The order of the sinks fixes the rounding of the sum: each cell counts where it first appears.
  if (stamp_.size() < netlist.cells()) {
    stamp_.resize(netlist.cells(), 0);
  }
  if (++mark_ == 0) {
    std::ranges::fill(stamp_, 0);
    std::ranges::fill(color_stamp_, 0);
    ++mark_;
  }
  const auto count = [&](uint32_t cell) {
    if (stamp_[cell] == mark_) {
      return;
    }
    stamp_[cell] = mark_;
    const auto type = netlist.type_of(cell);
    if (type == Cell_types::input_port_type || type == Cell_types::output_port_type) {
      ++ports;
    } else {
      ++cells;
      footprint += area_[type];
      if (cell < context_.size() && color_stamp_[context_[cell]] != mark_) {
        color_stamp_[context_[cell]] = mark_;
        ++colors;
        area += estimate_->regions->colors[context_[cell]];
      }
    }
  };
  count(netlist.cell_of(driver));
  for (const auto sink : sinks) {
    count(netlist.cell_of(sink));
  }
  const auto region = physical::endpoint_footprint(footprint, cells, ports, estimate_->reference_area_um2);
  const double length = estimate_->length(sinks.size(), region);
  region_.endpoint_um2 = static_cast<float>(region / static_cast<double>(sinks.size() + 1));
  if (!estimate_->color) {
    return estimate_->metal_um(length, sinks.size());
  }
  // The colors a net connects are neighbors, and a macro does not come between their cells. A pin of the design can be
  // anywhere around all of it.
  const auto& regions = *estimate_->regions;
  const auto reach = ports ? physical::Net_reach::port : colors > 1 ? physical::Net_reach::colors : physical::Net_reach::color;
  const double spread_um2 = ports ? regions.design : area;
  region_.spread_um2 = static_cast<float>(spread_um2);
  region_.reach = reach;
  const double spread = physical::color_wire_length(sinks.size(), spread_um2, regions.cell, estimate_->utilization, reach);
  return estimate_->metal_um(std::max(length, spread), sinks.size());
}

void visit_wires(const Netlist& netlist, const physical::Unplaced_wire& estimate, const std::function<void(uint32_t, double, std::span<const double>)>& visit,
                 std::span<const uint32_t> context) {
  Star_estimate star(netlist, estimate, context);
  std::vector<double> ways;
  for (uint32_t net = 0; net < netlist.nets(); ++net) {
    const auto sinks = netlist.sinks_of(net);
    const auto driver = netlist.driver_of(net);
    if (!sinks.empty() && driver != no_index) {
      const auto metal = star.metal(netlist, driver, sinks);
      ways.clear();
      for (const auto sink : sinks) {
        ways.push_back(star.way(netlist, metal, sink));
      }
      visit(net, metal.total(), ways);
    }
  }
}

void Star_estimate::net(const Netlist& netlist, uint32_t driver, std::span<const uint32_t> sinks, std::span<float> cap_ff, std::span<float> res_kohm) {
  const auto metal = this->metal(netlist, driver, sinks);
  // One C per net: the driver sees all of its metal. Without places every reader of a tree is at the mean distance.
  std::ranges::fill(cap_ff, static_cast<float>(metal.total() * estimate_->cap_ff_um));
  const auto place = [&](uint32_t pin) {
    const auto cell = netlist.cell_of(pin);
    return cell < places_.size() ? places_[cell] : physical::Place{kNowhere, kNowhere};
  };
  const auto from = place(driver);
  for (size_t i = 0; i < sinks.size(); ++i) {
    const auto to = place(sinks[i]);
    const double way = std::abs(from.x - to.x) + std::abs(from.y - to.y) + estimate_->access_um;
    res_kohm[i] = static_cast<float>(estimate_->way_resistance(std::isnan(way) ? this->way(netlist, metal, sinks[i]) : way, sinks.size()) / 1000);
  }
}

// `regions`: Virtual_tree::region of every net.
static Wire_model star_wire(const Netlist& netlist, const physical::Unplaced_wire& estimate, Star_estimate& star,
                            std::vector<Wire_model::Virtual_tree::Region>* regions = nullptr) {
  const size_t C = netlist.types().corners();
  Wire_model wire;
  wire.sharing = estimate.sharing;
  wire.net_cap_ff.assign(netlist.nets() * C, 0.f);
  wire.sink_delay_ps.assign(netlist.pins() * C, 0.f);
  wire.sink_slew_ps.assign(netlist.pins() * C, 0.f);
  wire.sink_res_kohm.assign(netlist.pins(), 0.f);
  if (regions) {
    regions->assign(netlist.nets(), {});
    wire.estimate = star.estimate();
  }
  std::vector<float> resistance;
  for (uint32_t net = 0; net < netlist.nets(); ++net) {
    const auto sinks = netlist.sinks_of(net);
    const auto driver = netlist.driver_of(net);
    if (sinks.empty() || driver == no_index) {
      continue;
    }
    resistance.resize(sinks.size());
    star.net(netlist, driver, sinks, std::span(wire.net_cap_ff).subspan(net * C, C), resistance);
    if (regions) {
      (*regions)[net] = star.region();
    }
    for (size_t i = 0; i < sinks.size(); ++i) {
      wire.sink_res_kohm[sinks[i]] = resistance[i];
    }
  }
  return wire;
}

Wire_model star_wire(const Netlist& netlist, const physical::Unplaced_wire& estimate, std::span<const uint32_t> context,
                     std::span<const physical::Place> places) {
  Star_estimate star(netlist, estimate, context, places);
  return star_wire(netlist, estimate, star);
}

namespace {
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

// Nearest driver first. Only report a complete, unambiguous physical
// path to an input port. A generated root or a multi-clock mux needs a
// separate interpretation and cannot certify a single-bank split.
std::vector<uint32_t> clock_drivers(const Bound_graph& bound, const Engine& engine, uint32_t sink) {
  const auto& net = *bound.netlist;
  std::vector<uint32_t> drivers;
  for (;;) {
    const auto wire = net.net_of(sink);
    const auto driver = wire == no_index ? no_index : net.driver_of(wire);
    if (driver == no_index || !engine.clock_network(driver) || std::ranges::find(drivers, driver) != drivers.end()) {
      return {};
    }
    drivers.push_back(driver);
    const auto cell = net.cell_of(driver);
    if (bound.cell_node[cell].is_invalid()) {
      return drivers;
    }
    const auto& type = net.types().type(net.type_of(cell));
    if (!type.clock_gate && (type.sequential || type.memory || type.latch)) {
      return {};
    }
    sink = no_index;
    for (uint32_t local = 0; local < type.pin_count; ++local) {
      const auto pin = net.pin(cell, local);
      if (net.pin_type(pin).direction == Direction::input && engine.clock_network(pin)) {
        if (sink != no_index) {
          return {};
        }
        sink = pin;
      }
    }
    if (sink == no_index) {
      return {};
    }
  }
}

void write_setup_path(rapidjson::Writer<rapidjson::StringBuffer>& w, std::span<const Path_point> path, const Bound_graph& bound, double unit_div) {
  const auto& netlist = *bound.netlist;
  const auto& types = netlist.types();
  w.StartArray();
  float previous = 0;
  for (const auto& point : path) {
    w.StartObject();
    w.Key("pin");
    w.String(pin_label(bound, point.pin).c_str());
    w.Key("at");
    w.Double(point.arrival_ps / unit_div);
    w.Key("delay");
    w.Double((point.arrival_ps - previous) / unit_div);
    if (netlist.is_driver(point.pin)) {
      w.Key("fanout");
      w.Uint64(netlist.sinks_of(netlist.net_of(point.pin)).size());
    }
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

void write_logic_depth(rapidjson::Writer<rapidjson::StringBuffer>& w, const Engine* engine, const Bound_graph& bound, const Report_inputs& inputs) {
  const auto& net = *bound.netlist;
  const auto& types = net.types();
  const auto depth = logic_depth(net);
  auto number = [&](const char* key, uint64_t value) {
    w.Key(key);
    w.Uint64(value);
  };
  auto real = [&](const char* key, double value) {
    w.Key(key);
    if (std::isfinite(value)) {
      w.Double(value);
    } else {
      w.Null();
    }
  };
  auto label = [&](const char* key, uint32_t pin) {
    w.Key(key);
    w.String(pin_label(bound, pin).c_str());
  };
  w.StartObject();
  // Without an SDC the engine uses a synthetic period to estimate delays.
  // Keep those estimates separate from constrained setup and hold checks.
  const bool constrained = engine && !inputs.sdc_text.empty();
  w.Key("timed");
  w.Bool(constrained);
  number("target", inputs.depth_max);
  number("cycles_cut", depth.loops);
  number("missing_support", depth.missing_support);
  real("fo4_ps", inputs.fo4_ps);
  // Ideal clocks also have hold checks. The full per-pin slack report is
  // reserved for propagated clocks, but a pre-placement comparison needs
  // to distinguish a clean corner from one with no checked endpoints.
  unsigned hold_checks = 0, hold_violations = 0;
  double hold_wns = std::numeric_limits<double>::infinity(), hold_tns = 0;
  if (constrained && engine->report().hold_computed) {
    for (const auto pin : engine->endpoint_pins()) {
      const auto slack = engine->hold_slack(pin);
      if (std::isfinite(slack)) {
        ++hold_checks;
        hold_violations += slack < 0;
        hold_wns = std::min<double>(hold_wns, slack);
        hold_tns += std::min(0.f, slack);
      }
    }
  }
  w.Key("hold");
  w.StartObject();
  number("checks", hold_checks);
  number("violations", hold_violations);
  real("wns_ps", hold_wns);
  real("tns_ps", hold_checks ? hold_tns : std::numeric_limits<double>::infinity());
  w.EndObject();
  uint32_t buffers = 0, inverters = 0, to_d = 0, from_q = 0, from_qn = 0;
  auto data_output = [&](uint32_t pin) {
    const auto& t = types.type(net.type_of(net.cell_of(pin)));
    return !t.sequential && !t.memory && !t.clock_gate && !t.latch && net.pin_type(pin).direction == Direction::output;
  };
  for (uint32_t c = 0; c < net.cells(); ++c) {
    const auto id = net.type_of(c);
    const auto& type = types.type(id);
    for (uint32_t local = 0; local < type.pin_count; ++local) {
      const auto& out = types.pin(id, local);
      if (!out.support || out.support->size() != 1) {
        continue;
      }
      buffers += out.identity;
      if (!out.inverting) {
        continue;
      }
      ++inverters;
      const auto n = net.net_of(net.pin(c, out.support->front()));
      if (n != no_index && net.driver_of(n) != no_index) {
        const auto driver = net.driver_of(n);
        const auto& shape = types.type(net.type_of(net.cell_of(driver))).clock_shape;
        if (shape.kind == liberty::Clock_cell_kind::flip_flop) {
          if (net.pin_type(driver).negative_state) {
            ++from_qn;
          } else {
            ++from_q;
          }
        }
      }
      const auto load = net.net_of(net.pin(c, local));
      if (load != no_index) {
        to_d += std::ranges::any_of(net.sinks_of(load), [&](uint32_t pin) {
          const auto& shape = types.type(net.type_of(net.cell_of(pin))).clock_shape;
          return shape.kind == liberty::Clock_cell_kind::flip_flop && shape.inputs.size() >= 2 && shape.inputs[1] == net.local_of(pin);
        });
      }
    }
  }
  number("buffer_outputs", buffers);
  number("inverter_outputs", inverters);
  number("inverters_to_d", to_d);
  number("inverters_from_q", from_q);
  number("inverters_from_qn", from_qn);

  auto witness = [&](const std::vector<uint32_t>& pins, const std::vector<Path_point>& timed, bool structural) {
    w.StartObject();
    w.Key("delay_source");
    w.String(timed.empty() ? "unavailable" : structural ? "structural_estimate" : "setup_predecessors");
    const auto launch = std::ranges::find_if(pins, [&](uint32_t p) { return net.pin_type(p).direction == Direction::output; });
    label("launch", launch == pins.end() ? pins.front() : *launch);
    label("capture", pins.back());
    if (engine && net.type_of(net.cell_of(pins.front())) == Cell_types::input_port_type) {
      const auto name = pin_label(bound, pins.front());
      for (const auto& entry : engine->constraints().inputs) {
        if (entry.late && entry.port == name) {
          const float delay = timed.empty() ? entry.delay_ps : entry.delay(timed.front().transition, false);
          real("input_delay_ps", delay);
          if (inputs.fo4_ps > 0) {
            real("input_fo4", delay / inputs.fo4_ps);
          }
          break;
        }
      }
    }
    uint32_t gates = 0, buf = 0, inv = 0, crossings = 0;
    double cells = 0, wires = 0, buffer_ps = 0;
    uint32_t last = no_index;
    w.Key("pins");
    w.StartArray();
    for (size_t i = 0; i < pins.size(); ++i) {
      const auto p = pins[i], c = net.cell_of(p);
      const auto& desc = net.pin_type(p);
      const bool logic = i && data_output(p);
      if (logic) {
        gates += !desc.identity;
        buf += desc.identity;
        inv += desc.inverting;
      }
      w.StartObject();
      label("pin", p);
      if (!bound.cell_node[c].is_invalid()) {
        w.Key("cell");
        w.String(types.type(net.type_of(c)).name.c_str());
        if (c < bound.cell_color.size()) {
          w.Key("color");
          w.Int(bound.cell_color[c]);
          if (last != no_index
              && (bound.cell_color[c] != bound.cell_color[last]
                  || (c < bound.cell_context.size() && last < bound.cell_context.size() && bound.cell_context[c] != bound.cell_context[last]))) {
            ++crossings;
          }
          last = c;
        }
      }
      if (!timed.empty()) {
        real("arrival_ps", timed[i].arrival_ps);
        w.Key("transition");
        w.String(timed[i].transition ? "fall" : "rise");
        if (i) {
          const double dt = timed[i].arrival_ps - timed[i - 1].arrival_ps;
          if (desc.direction == Direction::output) {
            cells += dt;
          } else {
            wires += dt;
          }
          if (logic && desc.identity) {
            buffer_ps += dt;
          }
        }
      }
      w.EndObject();
    }
    w.EndArray();
    number("gates", gates);
    number("buffers", buf);
    number("inverters", inv);
    number("crossings", crossings);
    if (!timed.empty()) {
      real("launch_ps", timed.front().arrival_ps);
      real("cell_ps", cells);
      real("buffer_ps", buffer_ps);
      real("wire_ps", wires);
    }
    w.EndObject();
  };
  std::array<std::vector<const Depth_path*>, 9> groups;
  for (const auto& p : depth.endpoints) {
    groups[3 * static_cast<size_t>(p.from) + static_cast<size_t>(p.to)].push_back(&p);
  }
  const char* names[] = {"reg_reg", "reg_output", "reg_macro", "input_reg", "input_output", "input_macro", "macro_reg", "macro_output", "macro_macro"};
  for (size_t g = 0; g < groups.size(); ++g) {
    auto& paths = groups[g];
    if (paths.empty()) {
      continue;
    }
    std::stable_sort(paths.begin(), paths.end(), [](auto a, auto b) { return a->gates < b->gates; });
    w.Key(names[g]);
    w.StartObject();
    number("endpoints", paths.size());
    number("median", paths[paths.size() / 2]->gates);
    number("p99", paths[paths.size() * 99 / 100]->gates);
    number("max", paths.back()->gates);
    uint64_t excess = 0, over = 0;
    std::vector<uint32_t> stages;
    for (auto p : paths) {
      stages.push_back(p->stages);
      if (inputs.depth_max && p->gates > inputs.depth_max) {
        ++over;
        excess += p->gates - inputs.depth_max;
      }
    }
    std::ranges::sort(stages);
    number("median_stages", stages[stages.size() / 2]);
    number("p99_stages", stages[stages.size() * 99 / 100]);
    number("max_stages", stages.back());
    number("over", over);
    number("excess", excess);
    w.Key("deepest");
    const auto pins = depth.trace(net, *paths.back());
    witness(pins, engine ? engine->estimate_path(pins) : std::vector<Path_point>{}, true);
    w.EndObject();
  }
  if (!constrained) {
    w.EndObject();
    return;
  }
  uint32_t worst = no_index;
  float slack = std::numeric_limits<float>::infinity();
  for (const auto pin : engine->endpoint_pins()) {
    const auto s = engine->endpoint_setup_slack(pin);
    if (s < slack) {
      worst = pin;
      slack = s;
    }
  }
  if (worst != no_index && engine->endpoint_path_covers_worst(worst)) {
    const auto points = engine->worst_path(worst);
    std::vector<uint32_t> pins;
    for (const auto& point : points) {
      pins.push_back(point.pin);
    }
    if (!pins.empty()) {
      w.Key("worst_setup");
      witness(pins, points, false);
    }
  }
  w.EndObject();
}

// Report each capture clock once. The engine keeps the falling edge as a separate clock,
// but both edges have to meet the same period. A clock with only fixed deadlines has no Fmax.
void write_clock_frequencies(rapidjson::Writer<rapidjson::StringBuffer>& w, const Engine& engine, const Bound_graph& bound, const Clock_reaches& reach) {
  const auto& report = engine.report();
  const auto& falling = engine.constraints().falling_clocks;
  w.Key("clock_frequencies");
  w.StartObject();
  for (size_t c = 0; c < report.clocks.size(); ++c) {
    const auto& clock = report.clocks[c];
    const auto found = reach.find(clock.name);
    if (found == reach.end()) {
      continue;  // falling-edge companion
    }
    const auto& limit = found->second;
    auto endpoints = clock.endpoints;
    auto wns = clock.wns_ps, tns = clock.tns_ps;
    if (c < falling.size()) {
      const auto& other = report.clocks[falling[c]];
      if (other.endpoints && (!endpoints || other.wns_ps < wns)) {
        wns = other.wns_ps;
      }
      endpoints += other.endpoints;
      tns += other.tns_ps;
    }
    const char* reason = !bound.mapping_complete()           ? "incomplete_mapping"
                         : report.unclocked_flops            ? "unbound_capture_clock"
                         : !report.unsupported.empty()       ? "incomplete_timing"
                         : !endpoints                        ? "no_constrained_endpoints"
                         : !(limit.shortest_ps > 0)          ? "no_period_dependent_checks"
                         : !std::isfinite(limit.shortest_ps) ? "invalid_period"
                                                             : nullptr;
    w.Key(clock.name.c_str());
    w.StartObject();
    w.Key("period_ps");
    w.Double(limit.requested_ps);
    w.Key("endpoints");
    w.Uint64(endpoints);
    if (endpoints) {
      w.Key("wns_ps");
      w.Double(wns);
      w.Key("tns_ps");
      w.Double(tns);
    }
    const auto frequency = [&](float shortest) {
      const char* unavailable = reason ? reason : !(shortest > 0) ? "no_period_dependent_checks" : !std::isfinite(shortest) ? "invalid_period" : nullptr;
      w.Key("frequency_status");
      w.String(unavailable ? unavailable : "available");
      w.Key("frequency_mhz");
      if (unavailable) {
        w.Null();
        if (shortest > 0 && std::isfinite(shortest)) {
          w.Key("timed_subset_period_ps");
          w.Double(shortest);
        }
      } else {
        w.Double(1e6 / shortest);
        w.Key("min_period_ps");
        w.Double(shortest);
      }
    };
    frequency(limit.shortest_ps);
    w.Key("path_groups");
    w.StartObject();
    const auto group = [&](const char* name, float shortest) {
      w.Key(name);
      w.StartObject();
      frequency(shortest);
      w.EndObject();
    };
    group("reg_to_reg", limit.paths.registers);
    group("port", limit.paths.ports);
    w.EndObject();
    w.EndObject();
  }
  w.EndObject();
}

// Setup evidence for the GUI and the final timing report. Walk all checks for coverage, then trace only the worst path.
void write_setup_summary(rapidjson::Writer<rapidjson::StringBuffer>& w, const Engine& engine, const Bound_graph& bound, double unit_div, bool include_corner,
                         const Clock_reaches& reach = {}, bool include_shortest = false) {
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
  // A missing clock removes its endpoints from the walk above. The remaining
  // paths are useful evidence but cannot establish a whole-design frequency.
  unbound_capture |= engine.report().unclocked_flops != 0;
  const double minimum_period = period ? double(*period) - worst_slack : 0;
  const char* unavailable = worst_endpoint == no_index             ? "no_constrained_endpoints"
                            : !bound.mapping_complete()            ? "incomplete_mapping"
                            : constraints.clocks.size() > 1        ? "multiple_clocks"
                            : !period                              ? "unverified_period_dependence"
                            : unbound_capture                      ? "unbound_capture_clock"
                            : !engine.report().unsupported.empty() ? "incomplete_timing"
                            : minimum_period <= 0                  ? "nonpositive_period"
                                                                   : nullptr;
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
  if (!reach.empty()) {
    write_clock_frequencies(w, engine, bound, reach);
    // On mixed edges the WNS path can have a shorter period requirement.
    // Only attach a trace when the measured period agrees with this
    // evaluation. Latch borrowing can require a separate timing solve.
    if (!constraints.common_full_cycle_period() && !unbound_capture && bound.mapping_complete() && engine.report().unsupported.empty()) {
      Engine::Period_limit check;
      (void)engine.needed_periods(nullptr, false, &check);
      const auto longest = std::ranges::max_element(reach, {}, [](const auto& c) { return c.second.shortest_ps; });
      if (!check.path.empty() && check.needed_ps == longest->second.shortest_ps) {
        w.Key("period_limit");
        w.StartObject();
        w.Key("endpoint");
        w.String(pin_label(bound, check.path.back().pin).c_str());
        w.Key("period_ps");
        w.Double(check.needed_ps);
        w.Key("target_ps");
        w.Double(check.target_ps);
        w.Key("budget_ps");
        w.Double(check.budget_ps);
        w.Key("slack_ps");
        w.Double(check.slack_ps);
        w.Key("path");
        write_setup_path(w, check.path, bound, unit_div);
        w.EndObject();
      }
    }
  }
  if (include_shortest && !reach.empty()) {
    w.Key("shortest_periods_ps");
    w.StartObject();
    for (const auto& [name, clock] : reach) {
      if (clock.shortest_ps > 0) {
        w.Key(name.c_str());
        w.Double(clock.shortest_ps);
      }
    }
    w.EndObject();
  }
  w.Key("frequency_mhz");
  if (unavailable) {
    w.Null();
  } else {
    w.Double(1e6 / minimum_period);
  }
  w.Key("frequency_status");
  w.String(unavailable ? unavailable : "available");
  if (worst_endpoint != no_index) {
    w.Key("worst_setup");
    w.StartObject();
    w.Key("endpoint");
    w.String(pin_label(bound, worst_endpoint).c_str());
    w.Key("slack_ps");
    w.Double(worst_slack);
    const bool traced = engine.endpoint_path_covers_worst(worst_endpoint);
    if (include_corner && traced) {
      w.Key("corner");
      w.String(bound.netlist->types().corner_name(engine.path_corner()).c_str());
    }
    w.Key("path");
    if (traced) {
      write_setup_path(w, engine.worst_path(worst_endpoint), bound, unit_div);
    } else {
      w.Null();
    }
    w.EndObject();
  }
  w.EndObject();
}

}  // namespace

std::string setup_summary_json(const Engine& engine, const Bound_graph& bound, bool include_corner) {
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  write_setup_summary(writer, engine, bound, 1.0, include_corner);
  return buffer.GetString();
}

// Enumerate Liberty inputs, including those that never became timer endpoints.
// A census of finite slacks alone silently loses a missing check.
std::string clock_audit_json(const Physical_ranker& ranker, const Feedback& feedback) {
  const auto& bound = *ranker.bound();
  const auto& engine = *ranker.engine();
  const auto& net = *bound.netlist;
  const auto& report = engine.report();
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> w(buffer);
  const auto value = [&](const char* key, double number) {
    w.Key(key);
    if (std::isfinite(number)) {
      w.Double(number);
    } else {
      w.Null();
    }
  };
  const auto count = [&](const char* key, size_t n) {
    w.Key(key);
    w.Uint64(n);
  };
  w.StartObject();
  count("schema_version", 1);
  w.Key("path_corner");
  w.String(net.types().corner_name(engine.path_corner()).c_str());
  value("setup_wns_ps", report.wns_ps);
  value("setup_tns_ps", report.tns_ps);
  w.Key("hold_computed");
  w.Bool(report.hold_computed);
  w.Key("domains");
  w.StartArray();
  for (const auto& domain : report.clocks) {
    w.StartObject();
    w.Key("clock");
    w.String(domain.name.c_str());
    value("period_ps", domain.period_ps);
    count("endpoints", domain.endpoints);
    value("setup_wns_ps", domain.wns_ps);
    value("setup_tns_ps", domain.tns_ps);
    if (report.hold_computed) {
      value("hold_wns_ps", domain.hold_wns_ps);
      value("hold_tns_ps", domain.hold_tns_ps);
    }
    w.EndObject();
  }
  w.EndArray();
  count("unclocked_flops", report.unclocked_flops);
  count("unclocked_endpoints", report.unclocked_endpoints);
  count("stopped_flops", report.stopped_flops);
  count("untimed_cells", net.untimed_cells());
  count("unmapped_nodes", bound.unmapped_nodes);
  count("opaque_cells", bound.opaque_cells);
  count("unresolved_sinks", bound.unresolved_sinks);
  count("undriven_sinks", bound.undriven_sinks);
  count("multiple_driver_sinks", bound.multiple_driver_sinks);
  count("slew_violations", report.slew_violations);
  count("capacitance_violations", report.capacitance_violations);
  count("fanout_violations", report.fanout_violations);
  w.Key("unsupported_clock_phase");
  w.Bool(report.unsupported_clock_phase);
  w.Key("unchecked_clock_gate");
  w.Bool(net.has_unchecked_clock_gate());
  w.Key("model_conflict");
  const auto conflict = net.model_conflict();
  if (conflict.empty()) {
    w.Null();
  } else {
    w.String(conflict.data(), conflict.size());
  }
  w.Key("unsupported");
  w.StartArray();
  for (const auto& item : ranker.unsupported()) {
    w.String(item.c_str());
  }
  for (const auto& item : report.unsupported) {
    w.String(item.c_str());
  }
  w.EndArray();
  // Only report substitutions on instantiated cells in active views.
  // A library can have unused cells without a corresponding fast view.
  w.Key("borrowed_arcs");
  w.StartArray();
  if (engine.corners() > 1) {
    for (uint32_t cell = 0; cell < net.cells(); ++cell) {
      for (const auto& arc : net.types().arcs(net.type_of(cell))) {
        const auto mask = engine.borrowed_corners(cell, arc);
        if (!mask) {
          continue;
        }
        for (size_t k = 0; k < engine.corners(); ++k) {
          if (!(mask & (1u << k))) {
            continue;
          }
          w.StartObject();
          w.Key("corner");
          w.String(net.types().corner_name(k).c_str());
          w.Key("from");
          w.String(pin_label(bound, net.pin(cell, arc.from)).c_str());
          w.Key("to");
          w.String(pin_label(bound, net.pin(cell, arc.to)).c_str());
          w.Key("kind");
          w.String(arc.kind == Arc_kind::setup ? "setup" : arc.kind == Arc_kind::hold ? "hold" : "delay");
          w.EndObject();
        }
      }
    }
  }
  w.EndArray();
  // Describe the graph actually timed, independently of DEF net names and
  // extracted RC. A geometrically clean route can connect the wrong pins.
  absl::flat_hash_map<uint32_t, std::string> ports;
  for (const auto& port : net.ports()) {
    ports.emplace(port.cell, port.internal ? port.name : "PIN:" + port.name);
  }
  w.Key("instances");
  w.StartArray();
  for (uint32_t cell = 0; cell < net.cells(); ++cell) {
    if (!bound.cell_node[cell].is_invalid()) {
      const auto name = bound.name(cell);
      w.StartArray();
      w.String(name.data(), name.size());
      w.String(net.types().type(net.type_of(cell)).name.c_str());
      w.EndArray();
    }
  }
  w.EndArray();
  const auto write_pin = [&](uint32_t pin) {
    if (const auto it = ports.find(net.cell_of(pin)); it != ports.end()) {
      w.String(it->second.c_str());
    } else {
      w.String(pin_label(bound, pin).c_str());
    }
  };
  w.Key("signal_nets");
  w.StartArray();
  for (uint32_t i = 0; i < net.nets(); ++i) {
    const auto sinks = net.sinks_of(i);
    if (sinks.empty()) {
      continue;
    }
    w.StartArray();
    write_pin(net.driver_of(i));
    for (const auto sink : sinks) {
      write_pin(sink);
    }
    w.EndArray();
  }
  w.EndArray();
  const auto write_slacks = [&](uint32_t pin) {
    value("setup_ps", engine.endpoint_setup_slack(pin));
    value("hold_ps", engine.hold_slack(pin));
    w.Key("corners");
    w.StartArray();
    for (size_t k = 0; k < engine.corners(); ++k) {
      const auto edges = engine.edge_slacks(pin, k);
      w.StartObject();
      w.Key("name");
      w.String(net.types().corner_name(k).c_str());
      if (edges.setup_corner) {
        value("setup_rise_ps", edges.setup_ps[0]);
        value("setup_fall_ps", edges.setup_ps[1]);
      }
      if (edges.hold_corner) {
        value("hold_rise_ps", edges.hold_ps[0]);
        value("hold_fall_ps", edges.hold_ps[1]);
      }
      w.EndObject();
    }
    w.EndArray();
  };
  w.Key("outputs");
  w.StartArray();
  for (const auto& port : net.ports()) {
    if (port.input || port.internal) {
      continue;
    }
    const auto pin = net.pin(port.cell, 0);
    if (engine.case_fixed(pin)) {
      continue;
    }
    w.StartObject();
    w.Key("pin");
    w.String(port.name.c_str());
    write_slacks(pin);
    w.EndObject();
  }
  w.EndArray();
  size_t missing_checks = 0, missing_pulses = 0, bad_pulses = 0, pulses = 0, unspecified = 0;
  w.Key("pins");
  w.StartArray();
  for (uint32_t cell = 0; cell < net.cells(); ++cell) {
    const auto& type = net.types().type(net.type_of(cell));
    if (!type.clock_gate && !type.sequential && !type.memory && !type.latch) {
      continue;
    }
    const bool gate = type.clock_gate || net.gating_latch(cell);
    for (uint32_t local = 0; local < type.pin_count; ++local) {
      const auto pin = net.pin(cell, local);
      const auto& port = net.pin_type(pin);
      if (port.direction != Direction::input) {
        continue;
      }
      const auto label = pin_label(bound, pin);
      w.StartObject();
      w.Key("pin");
      w.String(label.c_str());
      w.Key("cell");
      w.String(type.name.c_str());
      w.Key("gate");
      w.Bool(gate);
      if (!gate && net.gating_storage(cell) && local == type.clock_shape.inputs[1]) {
        w.Key("sampled_enable");
        w.Bool(true);
      }
      w.Key("clock_pin");
      w.Bool(port.clock);
      if (const auto* row = feedback.find_label(label)) {
        count("violations", row->violations);
        if (row->load_ff) {
          value("load_ff", *row->load_ff);
        }
        if (row->slew) {
          value("slew_ps", *row->slew * feedback.time_unit_ps);
        }
      }
      if (port.clock) {
        const bool propagated = engine.propagated_clock_sink(pin);
        w.Key("propagated");
        w.Bool(propagated);
        if (!propagated) {
          ++missing_pulses;
        } else {
          const auto& clock = engine.clock_at(pin);
          w.Key("clock");
          w.String(clock.name.c_str());
          value("source_high_ps", clock.high_ps.value_or(clock.period_ps * .5f));
          w.Key("clock_drivers");
          w.StartArray();
          for (const auto driver : clock_drivers(bound, engine, pin)) {
            w.String(pin_label(bound, driver).c_str());
          }
          w.EndArray();
          w.Key("corners");
          w.StartArray();
          for (size_t k = 0; k < engine.corners(); ++k) {
            const auto check = engine.pulse_check(pin, k);
            w.StartObject();
            w.Key("name");
            w.String(net.types().corner_name(k).c_str());
            w.Key("supported");
            w.Bool(check.supported);
            missing_pulses += !check.supported;
            for (unsigned t = 0; t < 2; ++t) {
              const auto early = engine.clock_edge(pin, k, t, true);
              const auto late = engine.clock_edge(pin, k, t, false);
              w.Key(t ? "low" : "high");
              w.StartObject();
              w.Key("source_edge");
              w.String(early.inverted != late.inverted ? "mixed" : (t == 0) != early.inverted ? "rise" : "fall");
              value("early_ps", early.arrival);
              value("late_ps", late.arrival);
              value("early_slew_ps", early.slew);
              value("late_slew_ps", late.slew);
              if (check.supported) {
                const auto width = check.width_ps[t];
                value("width_ps", width);
                if (auto minimum = check.minimum_ps[t]) {
                  ++pulses;
                  value("minimum_ps", *minimum);
                  value("slack_ps", width - *minimum);
                } else {
                  ++unspecified;
                }
                bad_pulses += width <= 0 || width < check.minimum_ps[t].value_or(0);
              }
              w.EndObject();
            }
            w.EndObject();
          }
          w.EndArray();
        }
      } else {
        const auto check = engine.gate_checks(pin);
        const bool fixed = engine.case_fixed(pin);
        w.Key("fixed");
        w.Bool(fixed);
        w.Key("complete");
        w.Bool(check.complete);
        missing_checks += !fixed && !check.complete;
        count("setup_edges", check.setup_edges);
        count("hold_edges", check.hold_edges);
        write_slacks(pin);
      }
      w.EndObject();
    }
  }
  w.EndArray();
  count("incomplete_inputs", missing_checks);
  count("missing_pulse_checks", missing_pulses);
  count("pulse_checks", pulses);
  count("unspecified_phases", unspecified);
  count("pulse_violations", bad_pulses);
  w.EndObject();
  return buffer.GetString();
}

Depth_score score_depth(Synth_timing& session, uint32_t limit, bool timed) {
  Depth_score score;
  const auto& engine = session.engine();
  const auto& bound = session.bound();
  const auto& net = *bound.netlist;
  const auto depth = logic_depth(net);
  score.unresolved = depth.missing_support + bound.unmapped_nodes + bound.opaque_cells + bound.unresolved_sinks + bound.multiple_driver_sinks
                     + bound.undriven_sinks + session.unsupported().size();
  score.loops = depth.loops + net.loop_pins().size();
  if (timed) {
    score.unresolved += engine.report().unclocked_endpoints + engine.report().unsupported_clock_phase;
  }
  score.wires = net.nets();
  for (uint32_t cell = 0; cell < net.cells(); ++cell) {
    if (bound.cell_node[cell].is_invalid()) {
      continue;
    }
    const auto& type = net.types().type(net.type_of(cell));
    score.area += type.area;
    score.macros += type.memory;
    ++score.cells;
  }
  for (const auto& path : depth.endpoints) {
    auto& value = score.endpoints[pin_label(bound, path.capture)].depth[static_cast<unsigned>(path.from)];
    if (value) {
      score.ambiguous = true;
    }
    value = path.gates;
  }
  if (timed) {
    for (const auto pin : engine.endpoint_pins()) {
      const auto setup = engine.endpoint_setup_slack(pin), hold = engine.hold_slack(pin);
      if (!std::isfinite(setup) && !std::isfinite(hold)) {
        continue;
      }
      auto& end = score.endpoints[pin_label(bound, pin)];
      if (end.setup || end.hold) {
        score.ambiguous = true;
      }
      end.clock = engine.endpoint_clock(pin);
      if (std::isfinite(setup)) {
        end.setup = setup;
        end.budget = engine.setup_budget_ps(pin);
      }
      if (std::isfinite(hold)) {
        end.hold = hold;
      }
    }
  }
  score.summarize(limit);
  return score;
}

namespace {
template <class Fn>
void clock_plan_pins(const Bound_graph& bound, Fn visit) {
  const auto& net = *bound.netlist;
  for (uint32_t cell = 0; cell < net.cells(); ++cell) {
    const auto& type = net.types().type(net.type_of(cell));
    if (!type.clock_gate && !type.sequential) {
      continue;
    }
    for (uint32_t local = 0; local < type.pin_count; ++local) {
      const auto pin = net.pin(cell, local);
      const auto& port = net.pin_type(pin);
      if (port.direction == Direction::input && (port.clock || type.clock_gate)) {
        visit(cell, local, pin);
      }
    }
  }
}
}  // namespace

void Clock_plan::capture(const Physical_ranker& ranker, const std::map<std::string, std::string>& aliases) {
  if (!ranker.bound() || !ranker.engine()) {
    throw std::runtime_error("PCRS clock feedback needs a timed physical tree");
  }
  const auto& bound = *ranker.bound();
  const auto& engine = *ranker.engine();
  const auto& net = *bound.netlist;
  const auto corners = engine.corners();
  const auto& wire = engine.wire();
  copies = aliases;
  const auto original = [&](uint32_t cell) {
    std::string name(bound.name(cell));
    const auto match = copies.find(name);
    return match == copies.end() ? name : match->second;
  };
  clock_plan_pins(bound, [&](uint32_t cell, uint32_t local, uint32_t pin) {
    const auto& port = net.pin_type(pin);
    const auto label = original(cell) + ":" + port.name;
    const auto n = net.net_of(pin);
    if (n == no_index) {
      throw std::runtime_error("unconnected PCRS clock feedback pin " + label);
    }
    if (port.clock) {
      if (!engine.propagated_clock_sink(pin)) {
        throw std::runtime_error("no propagated PCRS clock for " + label);
      }
      const auto drivers = clock_drivers(bound, engine, pin);
      if (drivers.empty()) {
        throw std::runtime_error("ambiguous PCRS clock ancestry for " + label);
      }
      auto& sink = sinks[label];
      const bool first = sink.edges.empty();
      if (first) {
        sink.edges.resize(corners);
        sink.load_ff.resize(corners);
        for (const auto driver : drivers) {
          const auto source = net.cell_of(driver);
          if (net.types().type(net.type_of(source)).clock_gate) {
            sink.gate = original(source);
            break;
          }
        }
      }
      // Multiple physical copies share one logical check. Use the earliest
      // setup capture and latest hold capture on that check.
      for (size_t k = 0; k < corners; ++k) {
        auto& edge = sink.edges[k];
        sink.load_ff[k] = std::max(sink.load_ff[k], engine.net_load_ff(n, k));
        for (unsigned i = 0; i < 4; ++i) {
          const auto sample = engine.clock_edge(pin, k, i % 2, i < 2);
          if (first || (i < 2 ? sample.arrival < edge.arrival[i] : sample.arrival > edge.arrival[i])) {
            edge.arrival[i] = sample.arrival;
            edge.slew[i] = sample.slew;
          }
        }
      }
      return;
    }
    auto& control = controls[label];
    const bool first = control.empty();
    control.resize(corners);
    const auto type = net.type_of(cell);
    for (size_t k = 0; k < corners; ++k) {
      auto& cost = control[k];
      // Shared controls own a fraction of the net wire per tap. The
      // timing engine already charges the original mapped input pin.
      if (!wire.net_cap_ff.empty()) {
        cost.wire_ff += wire.net_cap_ff.at(n * corners + k) / net.sinks_of(n).size();
      }
      if (copies.contains(std::string(bound.name(cell)))) {
        cost.extra_pin_ff += std::max(net.types().pin_cap(type, local, k, 0), net.types().pin_cap(type, local, k, 1));
      }
      const auto delay = engine.wire_delay(pin, k);
      cost.delay_ps = std::max(cost.delay_ps, delay);
      cost.hold_delay_ps = first ? delay : std::min(cost.hold_delay_ps, delay);
      if (!wire.sink_slew_ps.empty()) {
        cost.slew_ps = std::max(cost.slew_ps, wire.sink_slew_ps.at(pin * corners + k));
      }
    }
  });
  if (sinks.empty() || controls.empty()) {
    throw std::runtime_error("PCRS clock feedback needs characterized integrated gates and clock sinks");
  }
}

void Clock_plan::bind(const Bound_graph& bound, Constraints& constraints) const {
  if (!constraints.sink_latencies.empty() || std::ranges::any_of(constraints.clocks, [](const auto& c) { return c.propagated; })) {
    throw std::runtime_error("PCRS clock feedback conflicts with explicit sink latency or propagated clocks");
  }
  const auto& net = *bound.netlist;
  std::map<std::string, uint32_t> seen;
  clock_plan_pins(bound, [&](uint32_t, uint32_t, uint32_t pin) {
    const auto label = pin_label(bound, pin);
    if (!seen.emplace(label, pin).second) {
      throw std::runtime_error("ambiguous BSYN clock feedback pin " + label);
    }
    if (!net.pin_type(pin).clock) {
      if (!controls.contains(label)) {
        throw std::runtime_error("unmatched BSYN gate control " + label);
      }
      return;
    }
    auto it = sinks.find(label);
    if (it == sinks.end() || it->second.edges.size() != net.types().corners()) {
      throw std::runtime_error("unmatched BSYN clock sink or corner " + label);
    }
    constraints.sink_latencies.emplace(pin, it->second.edges.front().arrival);
    constraints.projected_clocks.emplace(pin, it->second.edges);
  });
  if (seen.size() != sinks.size() + controls.size()) {
    throw std::runtime_error("BSYN gate or register set changed after PCRS clock prediction");
  }
}

void Clock_plan::apply(const Bound_graph& bound, const Engine& engine, Wire_model& wire) const {
  const auto& net = *bound.netlist;
  const auto corners = net.types().corners();
  wire.net_cap_ff.resize(net.nets() * corners);
  wire.sink_delay_ps.resize(net.pins() * corners);
  wire.sink_slew_ps.resize(net.pins() * corners);
  std::map<uint32_t, std::vector<uint32_t>> taps;
  clock_plan_pins(bound, [&](uint32_t, uint32_t, uint32_t pin) {
    if (!net.pin_type(pin).clock) {
      if (net.net_of(pin) == no_index) {
        throw std::runtime_error("disconnected BSYN control " + pin_label(bound, pin));
      }
      taps[net.net_of(pin)].push_back(pin);
      return;
    }
    const auto drivers = clock_drivers(bound, engine, pin);
    std::string_view gate;
    for (const auto driver : drivers) {
      const auto source = net.cell_of(driver);
      if (net.types().type(net.type_of(source)).clock_gate) {
        gate = bound.name(source);
        break;
      }
    }
    const auto label = pin_label(bound, pin);
    if (drivers.empty() || gate != sinks.at(label).gate) {
      throw std::runtime_error("BSYN gate ancestry changed after clock prediction for " + label);
    }
  });
  for (const auto& [n, pins] : taps) {
    const auto readers = net.sinks_of(n).size();
    for (size_t k = 0; k < corners; ++k) {
      auto& cap = wire.net_cap_ff.at(n * corners + k);
      cap *= float(readers - pins.size()) / readers;
      for (const auto pin : pins) {
        const auto& cost = controls.at(pin_label(bound, pin)).at(k);
        cap += cost.wire_ff + cost.extra_pin_ff;
        wire.sink_delay_ps[pin * corners + k] = cost.delay_ps;
        if (!wire.sink_res_kohm.empty()) {
          wire.sink_res_kohm[pin] = 0;
        }
        if (k + 1 == corners && cost.hold_delay_ps != cost.delay_ps) {
          wire.gate_hold_delay_ps.emplace(pin, cost.hold_delay_ps);
        }
        wire.sink_slew_ps[pin * corners + k] = cost.slew_ps;
      }
    }
  }
}

std::string Clock_plan::json() const {
  rapidjson::StringBuffer buf;
  rapidjson::Writer<rapidjson::StringBuffer> w(buf);
  w.StartObject();
  w.Key("copies");
  w.StartObject();
  for (const auto& [name, source] : copies) {
    w.Key(name.c_str());
    w.String(source.c_str());
  }
  w.EndObject();
  w.Key("sinks");
  w.StartObject();
  for (const auto& [name, sink] : sinks) {
    w.Key(name.c_str());
    w.StartObject();
    w.Key("gate");
    w.String(sink.gate.c_str());
    w.Key("corners");
    w.StartArray();
    for (size_t k = 0; k < sink.edges.size(); ++k) {
      w.StartObject();
      w.Key("load_ff");
      w.Double(sink.load_ff[k]);
      w.Key("arrival_ps");
      w.StartArray();
      for (float x : sink.edges[k].arrival) {
        w.Double(x);
      }
      w.EndArray();
      w.Key("slew_ps");
      w.StartArray();
      for (float x : sink.edges[k].slew) {
        w.Double(x);
      }
      w.EndArray();
      w.EndObject();
    }
    w.EndArray();
    w.EndObject();
  }
  w.EndObject();
  w.Key("controls");
  w.StartObject();
  for (const auto& [name, costs] : controls) {
    w.Key(name.c_str());
    w.StartArray();
    for (const auto& cost : costs) {
      w.StartObject();
      w.Key("wire_ff");
      w.Double(cost.wire_ff);
      w.Key("extra_pin_ff");
      w.Double(cost.extra_pin_ff);
      w.Key("delay_ps");
      w.Double(cost.delay_ps);
      w.Key("hold_delay_ps");
      w.Double(cost.hold_delay_ps);
      w.Key("slew_ps");
      w.Double(cost.slew_ps);
      w.EndObject();
    }
    w.EndArray();
  }
  w.EndObject();
  w.EndObject();
  return buf.GetString();
}

struct Synth_timing::State {
  std::shared_ptr<const Clock_plan> clock_plan;
  Sdc_units units;
  std::shared_ptr<const Cell_types> types;  // the netlist points at it
  Bound_graph bound;
  Constraints requested, constraints;  // before and after `setup_periods`
  Clock_periods setup_periods;         // Report_inputs::setup_periods
  Options options;
  physical::Unplaced_wire wire;
  std::shared_ptr<const physical::Region_areas> wire_regions;
  std::unique_ptr<Placed_wires> placed;
  uint32_t virtual_input_type = no_index;  // Report_inputs::virtual_input_buffer; no_index: inputs drive directly
  uint32_t virtual_input_fanout = 16;
  Tree_order virtual_order = Tree_order::balanced;
  std::vector<uint32_t> virtual_input_strengths;
  Report_inputs::Data_limits virtual_data_limits;
  std::optional<Tree_plan> trees;
  absl::flat_hash_map<uint32_t, Output_stage> outputs;  // by port: Report_inputs::virtual_outputs
  bool plans = false, reorder = false;
  std::vector<std::string> unsupported;
  std::unique_ptr<Engine> engine;
  Sdc_reading sdc;  // without a Synth_library_cache
};

std::shared_ptr<const Cell_types> cell_types(const Report_inputs& inputs, Sdc_units* units) {
  const auto& cache = inputs.library_cache;
  std::unique_lock<std::mutex> lock;
  if (cache) {
    lock = std::unique_lock(cache->mutex);
  }
  if (cache && cache->types && cache->setup_name == inputs.corner_name && cache->hold_name == inputs.hold_corner_name && cache->setup == inputs.liberty_text
      && cache->hold == inputs.hold_liberty_text && cache->model == inputs.model) {
    if (units) {
      *units = cache->units;
    }
    return cache->types;
  }
  const auto liberty = liberty::timing::parse_shared(inputs.liberty_text);
  std::shared_ptr<const liberty::timing::Library> hold;
  if (!inputs.hold_liberty_text.empty()) {
    hold = liberty::timing::parse_shared(inputs.hold_liberty_text);
  }
  const std::array<const liberty::timing::Library*, 2> libraries{liberty.get(), hold.get()};
  const std::array<std::string, 2> corner_names{inputs.corner_name.empty() ? "corner0" : inputs.corner_name, inputs.hold_corner_name};
  const size_t corners = hold ? 2 : 1;
  auto types = std::make_shared<const Cell_types>(Cell_types::build(std::span(libraries).first(corners), std::span(corner_names).first(corners), inputs.model));
  const Sdc_units read{liberty->time_unit_ps, liberty->capacitance_unit_ff};
  if (units) {
    *units = read;
  }
  if (cache) {
    cache->types.reset();  // no stale hit if allocating a new key fails
    cache->setup = inputs.liberty_text;
    cache->hold = inputs.hold_liberty_text;
    cache->setup_name = inputs.corner_name;
    cache->hold_name = inputs.hold_corner_name;
    cache->model = inputs.model;
    cache->units = read;
    cache->types = types;
  }
  return types;
}

std::optional<Output_stage> output_stage(const Cell_types& types, uint32_t driver, uint32_t pin, std::span<const uint32_t> strengths, float load_ff) {
  const auto drive_of = [&](uint32_t type, uint32_t output) -> const Arc* {
    for (const auto& arc : types.arcs_into(type, output)) {
      if ((arc.kind == Arc_kind::combinational || arc.kind == Arc_kind::launch) && types.table(arc, 0, 0, 0) != no_index) {
        return &arc;
      }
    }
    return nullptr;
  };
  const auto through = [&](uint32_t type) {
    const Arc* arc = nullptr;
    for (uint32_t local = 0; local < types.type(type).pin_count && !arc; ++local) {
      arc = drive_of(type, local);
    }
    return arc;
  };
  const auto* front = drive_of(driver, pin);
  struct Choice {
    Output_stage stage;
    float delay, area;
  };
  std::vector<Choice> choices;
  bool within = false;  // the limits of one
  for (const auto type : strengths) {
    const auto* arc = through(type);
    if (!arc) {
      continue;
    }
    if (!front) {
      front = arc;  // an input port
    }
    const auto input = std::max(types.pin_cap(type, arc->from, 0, 0), types.pin_cap(type, arc->from, 0, 1));
    const auto [before, slew] = types.drive(*front, 10.f, input);
    const auto [delay, out] = types.drive(*arc, slew, load_ff);
    const auto cap = types.max_capacitance(type, arc->to, 0), transition = types.max_transition(type, arc->to, 0);
    const bool legal = (cap <= 0 || load_ff <= cap) && (transition <= 0 || out <= transition);
    if (legal && !within) {
      choices.clear();
      within = true;
    }
    if (legal || !within) {
      choices.push_back({
          {type, input, load_ff, delay},
          before + delay, types.type(type).area
      });
    }
  }
  if (choices.empty()) {
    return {};
  }
  const auto fastest = *std::ranges::min_element(choices, {}, &Choice::delay);
  std::ranges::stable_sort(choices, {}, &Choice::area);
  return std::ranges::find_if(choices,
                              [&](const Choice& at) {
                                return at.delay <= fastest.delay
                                       || (at.area < fastest.area && at.delay - fastest.delay <= .2F * fastest.delay * (1 - at.area / fastest.area));
                              })
      ->stage;
}

namespace {

// The ports that get a buffer when the trees are built, on nets that other cells read too. Clocks wait for their tree, and a reset has its own.
absl::flat_hash_map<uint32_t, Output_stage> output_stages(const Netlist& netlist, const Constraints& constraints, const Report_inputs::Data_limits& data,
                                                          std::span<const uint32_t> strengths) {
  absl::flat_hash_map<std::string_view, float> loads;
  for (const auto& output : constraints.outputs) {
    loads.emplace(output.port, output.load_ff);
  }
  const auto port = [&](uint32_t pin) { return netlist.type_of(netlist.cell_of(pin)) <= Cell_types::output_port_type; };
  absl::flat_hash_map<uint32_t, Output_stage> result;
  for (const auto& at : netlist.ports()) {
    const auto load = loads.find(at.name);
    if (at.input || at.internal || load == loads.end()) {
      continue;
    }
    const auto net = netlist.net_of(netlist.first_pin(at.cell));
    const auto driver = net == no_index ? no_index : netlist.driver_of(net);
    if (driver == no_index || port(driver) || net >= data.caps.size() || !data.caps[net] || (net < data.reset.size() && data.reset[net])
        || std::ranges::all_of(netlist.sinks_of(net), port)) {
      continue;
    }
    if (const auto stage = output_stage(netlist.types(), netlist.type_of(netlist.cell_of(driver)), netlist.local_of(driver), strengths, load->second)) {
      result.emplace(at.cell, *stage);
    }
  }
  return result;
}

}  // namespace

Synth_timing::Synth_timing(hhds::Graph& top, const Report_inputs& inputs, Fanout_binding* fanout) {
  state_ = std::make_unique<State>();
  state_->types = cell_types(inputs, &state_->units);
  rebind(top, inputs, {}, fanout);
}

void Synth_timing::rebind(hhds::Graph& top, const Report_inputs& inputs, const Wire_adjust& adjust, Fanout_binding* fanout, bool reload) {
  auto& s = *state_;
  s.engine.reset();
  s.placed.reset();
  s.virtual_input_type = no_index;
  s.virtual_input_strengths.clear();
  // A rebind replaces every occurrence. Release the previous netlist
  // before building its replacement and the transient indices before STA.
  s.bound = {};
  s.virtual_data_limits = {};
  s.trees.reset();
  s.outputs.clear();
  s.plans = inputs.virtual_data_limits && !inputs.virtual_input_buffer.empty() && inputs.virtual_order == Tree_order::shield && !inputs.placed
            && !inputs.wire.places;
  if (reload) {
    s.types = cell_types(inputs, &s.units);
  }
  {
    Fanout_binding local;
    auto* binding = inputs.virtual_data_limits && !fanout ? &local : fanout;
    s.bound = bind_hier(top, *s.types, nullptr, binding);
    if (inputs.virtual_data_limits) {
      s.virtual_data_limits = inputs.virtual_data_limits(s.bound, *binding);
    }
    if (s.plans) {
      s.trees = Tree_plan::read(top, s.bound, *binding);
    }
    if (inputs.wire.places) {
      s.bound.cell_place = cell_places(s.bound, *inputs.wire.places);
    }
    s.placed = inputs.placed ? std::make_unique<Placed_wires>(s.bound, inputs.placed) : nullptr;
  }
  const bool clock_tree = inputs.physical_clock_tree || inputs.clock_plan;
  {
    const Bound_names names(s.bound);
    auto& reading = inputs.library_cache ? inputs.library_cache->sdc : s.sdc;
    s.constraints = resolve(*reading.read(inputs.sdc_text, s.units, *s.bound.netlist, &names), *s.bound.netlist, &names, clock_tree);
  }
  complete_constraints(s.constraints, *s.bound.netlist, inputs.sdc_text.empty(), true, Physical_ranker::Options{}.default_period_ps, inputs.io_load_ff,
                       clock_tree);
  if (inputs.physical_clock_tree) {
    for (auto& clock : s.constraints.clocks) {
      clock.propagated = true;
    }
  }
  if (s.placed) {
    const auto cuts = s.placed->cut_pins();
    s.constraints.cut_pins.insert(s.constraints.cut_pins.end(), cuts.begin(), cuts.end());
  }
  s.unsupported = s.constraints.unsupported;
  s.unsupported.insert(s.unsupported.end(), s.bound.unsupported.begin(), s.bound.unsupported.end());
  s.options.setup_corners = 1;
  s.options.threads = std::max(1u, inputs.threads);
  s.options.limit_margin = inputs.limit_margin;
  s.clock_plan = inputs.clock_plan;
  if (s.clock_plan) {
    s.clock_plan->bind(s.bound, s.constraints);
  }
  s.setup_periods = inputs.setup_periods;
  // Paths of ports only need launch groups of their own while they have a period of their own. Every group adds to the cost of an edit.
  const auto& clocks = s.constraints.clocks;
  if (std::ranges::any_of(clocks, [&](const Clock& clock) { return s.setup_periods.contains(port_period_key(clock.name, clocks)); })) {
    separate_port_paths(s.constraints, *s.bound.netlist);
  } else if (!s.setup_periods.empty()) {
    complete_clock_phases(s.constraints, *s.bound.netlist);
  }
  if (!inputs.virtual_input_buffer.empty() && inputs.virtual_input_fanout >= 2) {
    s.virtual_input_type = s.types->find(inputs.virtual_input_buffer);
    if (inputs.virtual_data_limits && s.virtual_input_type == no_index) {
      throw std::runtime_error("virtual buffer absent from timing library");
    }
    s.virtual_input_fanout = inputs.virtual_input_fanout;
    s.virtual_order = inputs.virtual_order;
    for (const auto& name : inputs.virtual_input_strengths) {
      if (const auto type = s.types->find(name); type != no_index) {
        s.virtual_input_strengths.push_back(type);
      }
    }
  }
  if (s.plans && inputs.virtual_outputs) {
    s.outputs = output_stages(*s.bound.netlist, s.constraints, s.virtual_data_limits, s.virtual_input_strengths);
    absl::flat_hash_map<std::string_view, const Output_stage*> stages;
    for (const auto& port : s.bound.netlist->ports()) {
      if (const auto* stage = port.input ? nullptr : output_stage(port.cell)) {
        stages.emplace(port.name, stage);
      }
    }
    for (auto& output : s.constraints.outputs) {
      if (const auto at = stages.find(output.port); at != stages.end()) {
        output.load_ff = at->second->input_ff;
        output.delay_ps += at->second->delay_ps;
      }
    }
  }
  s.requested = s.constraints;
  set_setup_periods(s.constraints, s.setup_periods);
  s.options.predict_gate_insertion = inputs.predict_gate_insertion && !s.clock_plan;
  s.options.clock_fanout = inputs.clock_fanout;
  s.options.critical_targets = inputs.critical_targets;
  s.wire = inputs.wire;
  evaluate(adjust);
}

Synth_timing::~Synth_timing() = default;

void Synth_timing::evaluate(const Wire_adjust& adjust, std::span<const uint8_t> retired) {
  auto& s = *state_;
  s.engine.reset();  // the engine of the netlist before the edits
  s.bound.netlist->commit_edits();
  s.engine = std::make_unique<Engine>(*s.bound.netlist, s.constraints, s.options);
  Wire_model wire;
  s.wire_regions.reset();
  std::vector<Wire_model::Virtual_tree::Region> regions;
  if (s.wire.active()) {
    Star_estimate star(*s.bound.netlist, s.wire, s.bound.cell_context, s.bound.cell_place, retired);
    wire = star_wire(*s.bound.netlist, s.wire, star, s.virtual_input_type != no_index ? &regions : nullptr);
    s.wire_regions = star.regions();
    if (s.placed) {
      s.placed->apply(wire);
      s.placed->add_virtual_trees(wire);
    }
  }
  // Mark eligible drivers. The engine decides which nets need trees from their current loads and wire delays.
  if (s.virtual_input_type != no_index) {
    const auto& netlist = *s.bound.netlist;
    for (uint32_t net = 0; net < netlist.nets(); ++net) {
      const auto driver = netlist.driver_of(net);
      if (driver == no_index) {
        continue;
      }
      const bool primary = netlist.type_of(netlist.cell_of(driver)) == Cell_types::input_port_type;
      const auto& data = s.virtual_data_limits;
      const auto limit = net < data.caps.size() ? data.caps[net] : primary ? s.virtual_input_fanout : 0u;
      if (limit < 2) {
        continue;
      }
      if (wire.net_virtual.empty()) {
        wire.net_virtual.assign(netlist.nets(), Wire_model::Virtual_tree{});
        wire.virtual_local = data.local;
        wire.virtual_fanout = data.fanout_by_type;
        wire.virtual_strengths = s.virtual_input_strengths;
        wire.virtual_inverters = data.inverters;
        wire.virtual_order = s.virtual_order;
      }
      wire.net_virtual[net] = {s.virtual_input_type,
                               limit,
                               true,
                               net < data.boundary.size() ? data.boundary[net] : 0u,
                               net < data.pair_entry.size() ? data.pair_entry[net] : Wire_model::Virtual_tree::Entry::plain,
                               net < data.reset.size() && data.reset[net],
                               net < regions.size() ? regions[net] : Wire_model::Virtual_tree::Region{}};
    }
  }
  if (s.trees && !wire.net_virtual.empty()) {
    wire.virtual_choice = s.trees->choice;
    wire.virtual_direct = s.trees->direct;
    wire.virtual_reorder = s.reorder;
  }
  if (adjust) {
    adjust(s.bound, wire);
  }
  if (s.clock_plan) {
    s.clock_plan->apply(s.bound, *s.engine, wire);
  }
  if (s.wire.active() || !wire.net_virtual.empty() || !wire.net_cap_ff.empty()) {
    s.engine->set_wire(std::move(wire));
  }
  s.engine->evaluate();
}

const Output_stage* Synth_timing::output_stage(uint32_t port_cell) const {
  const auto at = state_->outputs.find(port_cell);
  return at == state_->outputs.end() ? nullptr : &at->second;
}

bool Synth_timing::plans_trees() const { return state_->plans; }

const Tree_plan* Synth_timing::tree_plan() const { return state_->trees ? &*state_->trees : nullptr; }

void Synth_timing::use_trees(std::optional<Tree_plan> plan) { state_->trees = std::move(plan); }

void Synth_timing::keep_trees() {
  if (auto& s = *state_; s.plans) {
    s.trees = Tree_plan::of(*s.engine, *s.bound.netlist);
  }
}

void Synth_timing::order_trees(const Wire_adjust& adjust, std::span<const uint8_t> retired) {
  auto& s = *state_;
  if (!s.plans) {
    return;
  }
  if (!s.trees) {
    keep_trees();
  }
  s.reorder = true;
  evaluate(adjust, retired);
  s.reorder = false;
  keep_trees();
}

bool Synth_timing::improve_trees(const Wire_adjust& adjust, std::span<const uint8_t> retired) {
  auto& s = *state_;
  if (!s.trees) {
    return false;
  }
  const auto slack = [&] { return std::pair{s.engine->wns(), s.engine->tns()}; };
  const auto before = *s.trees;
  const auto had = slack();
  order_trees(adjust, retired);
  if (slack() > had) {
    return true;
  }
  s.trees = before;
  evaluate(adjust, retired);
  return false;
}

void Synth_timing::store_trees(hhds::Graph& top, const Fanout_binding& binding) {
  if (auto& s = *state_; s.trees) {
    s.trees->store(top, s.bound, binding, *s.engine);
  }
}

namespace {
// Only a setup check downstream of a transparent latch can change its
// required period as the latch moves. The output of a clocked latch launches
// in a state group, so a port check downstream must be a primary output.
struct Latch_destinations {
  bool registers = false, ports = false;
};

Latch_destinations latch_destinations(const Netlist& netlist) {
  Latch_destinations result;
  std::vector<uint8_t> behind(netlist.pins());
  for (const auto pin : netlist.order()) {
    const auto cell = netlist.cell_of(pin), type = netlist.type_of(cell), local = netlist.local_of(pin);
    if (netlist.is_driver(pin)) {
      behind[pin] = netlist.types().type(type).characterized_latch || std::ranges::any_of(netlist.types().links_into(type, local), [&](const auto& link) {
                      return link.combinational && behind[netlist.pin(cell, link.pin)];
                    });
    } else if (const auto net = netlist.net_of(pin); net != no_index && netlist.driver_of(net) != no_index && behind[netlist.driver_of(net)]) {
      behind[pin] = 1;
      result.registers |= std::ranges::contains(netlist.types().arcs_into(type, local), Arc_kind::setup, &Arc::kind);
    }
  }
  for (const auto& port : netlist.ports()) {
    if (!port.input && behind[netlist.first_pin(port.cell)]) {
      (port.internal ? result.registers : result.ports) = true;
    }
  }
  return result;
}

// A retiming can replace the initial engine. Keep its clock identities and first answer
// before asking for any new periods. With only edge-triggered paths that answer is final.
Clock_reaches measure_clock_reach(const Engine& initial, const Netlist& netlist, const Constraints& requested,
                                  const std::function<std::vector<float>(const Clock_periods&, std::vector<Engine::Path_periods>&)>& retime) {
  const auto clocks = initial.constraints().clocks;
  // The falling edge of a clock is a clock of its own to the engine. Both have one period.
  const auto falling = initial.constraints().falling_clocks;
  std::vector<bool> shadow(clocks.size(), false);
  for (const auto c : falling) {
    shadow[c] = true;
  }
  std::vector<float> now;
  for (const auto& clock : clocks) {
    now.push_back(clock.period_ps);
  }
  auto timed = now;
  std::vector<Engine::Path_periods> paths;
  auto limits = initial.needed_periods(&paths);
  const auto needed = [&](std::span<const float> asked) {
    if (!std::ranges::equal(asked, timed)) {
      Clock_periods periods;
      for (size_t c = 0; c < clocks.size(); ++c) {
        if (!shadow[c] && asked[c] > 0) {
          periods.emplace(clocks[c].name, asked[c]);
        }
      }
      limits = retime(periods, paths);
      timed.assign(asked.begin(), asked.end());
    }
    for (size_t c = 0; c < falling.size(); ++c) {
      limits[c] = limits[falling[c]] = std::max(limits[c], limits[falling[c]]);
      paths[c].registers = std::max(paths[c].registers, paths[falling[c]].registers);
      paths[c].ports = std::max(paths[c].ports, paths[falling[c]].ports);
    }
    return limits;
  };
  bool latches = false;
  for (uint32_t cell = 0; cell < netlist.cells() && !latches; ++cell) {
    latches = netlist.types().type(netlist.type_of(cell)).characterized_latch;
  }
  const auto shortest = latches ? shortest_periods(now, needed) : needed(now);
  auto measured = paths;
  if (latches) {
    // The limiting group already converged at the physical clock period.
    // A faster group may start borrowing at its own period. Solve only those
    // groups, together in one search, keeping the physical limits intact.
    std::optional<Latch_destinations> destinations;
    using Field = float Engine::Path_periods::*;
    std::vector<Field> secondary(clocks.size());
    auto trial = timed;
    for (size_t c = 0; c < clocks.size(); ++c) {
      auto& [registers, ports] = measured[c];
      if (shadow[c] || registers == ports) {
        continue;
      }
      const bool faster_ports = ports < registers;
      (faster_ports ? registers : ports) = shortest[c];
      if (!(std::min(ports, registers) > 0)) {
        continue;
      }
      if (!destinations) {
        destinations = latch_destinations(netlist);
      }
      if (faster_ports ? destinations->ports : destinations->registers) {
        secondary[c] = faster_ports ? &Engine::Path_periods::ports : &Engine::Path_periods::registers;
        trial[c] = measured[c].*secondary[c];
      }
    }
    if (trial != timed) {
      const auto refined = shortest_periods(trial, [&](std::span<const float> asked) {
        auto answer = needed(asked);
        for (size_t c = 0; c < clocks.size(); ++c) {
          answer[c] = secondary[c] ? paths[c].*secondary[c] : 0;
        }
        return answer;
      });
      for (size_t c = 0; c < clocks.size(); ++c) {
        if (secondary[c]) {
          measured[c].*secondary[c] = refined[c];
        }
      }
    }
  }
  Clock_reaches reaches;
  for (const auto& clock : requested.clocks) {
    const auto c = static_cast<size_t>(std::ranges::find(clocks, clock.name, &Clock::name) - clocks.begin());
    if (c < clocks.size() && !shadow[c]) {
      auto& reach = reaches[clock.name];
      reach = {clock.period_ps, shortest[c], measured[c]};
      if (reach.paths.registers > 0 && reach.paths.ports > 0) {
        reach.port_key = port_period_key(clock.name, clocks);
      }
    }
  }
  return reaches;
}
}  // namespace

Clock_reaches Synth_timing::clock_reach(const Wire_adjust& adjust) {
  auto& s = *state_;
  const auto time_with = [&](const Clock_periods& periods) {
    s.constraints = s.requested;
    set_setup_periods(s.constraints, periods);
    evaluate(adjust);
  };
  bool retimed = false;
  auto reach = measure_clock_reach(*s.engine, *s.bound.netlist, s.requested, [&](const Clock_periods& periods, auto& paths) {
    time_with(periods);
    retimed = true;
    return s.engine->needed_periods(&paths);
  });
  if (retimed) {
    time_with(s.setup_periods);
  }
  // A remap can leave only port checks. An existing port target still
  // overrides the clock target, so keep updating it under the same key.
  if (!s.setup_periods.empty()) {
    for (auto& [name, clock] : reach) {
      if (clock.port_key.empty() && clock.paths.ports > 0) {
        auto key = port_period_key(name, s.requested.clocks);
        if (s.setup_periods.contains(key)) {
          clock.port_key = std::move(key);
        }
      }
    }
  }
  return reach;
}

Engine& Synth_timing::engine() { return *state_->engine; }
const Bound_graph& Synth_timing::bound() const { return state_->bound; }
bool Synth_timing::aimed() const {
  return !state_->constraints.port_period_ps.empty()
         || !std::ranges::equal(state_->requested.clocks, state_->constraints.clocks, {}, &Clock::period_ps, &Clock::period_ps);
}
std::shared_ptr<const physical::Region_areas> Synth_timing::wire_regions() const { return state_->wire_regions; }
const std::vector<std::string>& Synth_timing::unsupported() const { return state_->unsupported; }

std::string structural_depth_json(hhds::GraphLibrary& library, std::string_view top, const Report_inputs& inputs) {
  const auto liberty = liberty::timing::parse_shared(inputs.liberty_text);
  const std::array corners{liberty.get()};
  const std::array names{inputs.corner_name};
  const auto types = Cell_types::build(corners, names);
  const auto io = library.find_io(top);
  if (!io || !io->get_graph()) {
    throw std::runtime_error(std::format("depth report: no module {}", top));
  }
  const auto bound = bind_hier(*io->get_graph(), types);
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  write_logic_depth(writer, nullptr, bound, inputs);
  return buffer.GetString();
}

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
  // design is evaluated once unless latch borrowing calls for another period.
  Synth_timing session(*io->get_graph(), inputs);
  Timed timed;
  timed.reach = session.clock_reach();
  const auto& engine = session.engine();
  const auto& bound = session.bound();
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
  // Clock qualification and its route ranker compare setup in both views.
  if (!inputs.clock_audit) {
    options.engine.setup_corners = 1;
  }
  options.engine.critical_targets = inputs.critical_targets;
  options.sdc_text = inputs.sdc_text;
  options.default_constraints = true;
  options.propagate_clocks = inputs.physical_clock_tree;
  options.output_load_ff = inputs.io_load_ff;
  options.model = inputs.model;
  const auto engine_options = options.engine;
  Physical_ranker ranker(std::move(options));
  if (inputs.clock_audit) {
    ranker.trace_worst_setup();
  }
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
  // Latch trials use the settled RC (including SI), leaving the ranker's requested-period
  // slacks, hold checks and path predecessors intact.
  const auto& engine = *timed.engine;
  timed.reach = measure_clock_reach(engine, *bound->netlist, engine.constraints(), [&](const Clock_periods& periods, auto& paths) {
    auto constraints = engine.constraints();
    set_setup_periods(constraints, periods);
    Engine trial(*bound->netlist, std::move(constraints), engine_options);
    trial.set_wire(engine.wire());
    trial.evaluate();
    return trial.needed_periods(&paths);
  });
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
  w.Key("unclocked_flops");
  w.Uint64(engine.report().unclocked_flops);
  w.Key("stopped_flops");  // behind a gate that never opens, or on a constant clock
  w.Uint64(engine.report().stopped_flops);
  w.Key("constraints_complete");
  w.Bool(engine.constraints().unsupported.empty());
  const auto& unsupported = timed.unsupported;
  w.Key("timing_cells_complete");
  w.Bool(bound.mapping_complete() && unsupported.empty() && engine.report().unsupported.empty());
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
    write_setup_summary(w, engine, bound, unit_div, inputs.clock_audit, timed.reach, !placed && timed.wns.value_or(0) < 0);
  }
  if (inputs.report_depth) {
    w.Key("logic_depth");
    write_logic_depth(w, &engine, bound, inputs);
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
    write_setup_path(w, engine.worst_path(ends.front().second), bound, unit_div);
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
    w.Key("wire_spread");
    w.String(inputs.wire.color ? "color" : "none");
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
    if (inputs.virtual_order != Tree_order::balanced) {
      // The most urgent loads of those trees, timed on the driver as the realization leaves them.
      w.Key("loads_on_root");
      w.Uint64(timed.engine->virtual_kept_sinks());
    }
    if (inputs.virtual_data_limits) {
      w.Key("internal_data");
      w.Bool(true);
      w.Key("estimated_buffers");
      w.Uint64(timed.engine->virtual_buffer_count());
      w.Key("estimated_area");
      w.Double(timed.engine->virtual_buffer_area());
    }
    w.EndObject();
  }
  if (placed && timed.feedback) {
    const auto& feedback = *timed.feedback;
    // The placed design: the RC it was timed with and every physical pin's timing, in time_unit_ps units.
    w.Key("parasitics");
    w.StartObject();
    w.Key("model");
    w.String(placed->stage == physical::Parasitics::Stage::placement ? inputs.parasitic_model.c_str() : placed->model());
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
    const auto pin_json = [&](const std::string& name, const livehd::timing::Feedback::Pin& pin) {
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
  w.Key("approximated");
  w.StartArray();
  for (const auto& a : constraints.approximated) {
    w.String(a.c_str());
  }
  w.EndArray();
  w.EndObject();
  w.EndArray();
  w.EndObject();
  return buffer.GetString();
}
}  // namespace

}  // namespace livehd::timing::fast
