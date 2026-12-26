// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// `lhd tool register`: the registers of a compiled design, one record per
// logical register of each module instance. The cells a mapped register was
// split into are one record. As in `lhd tool memory`, what the graph does not
// establish is null (`?` in the table).

#include <cstdio>
#include <format>
#include <print>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "bus_name.hpp"
#include "control_nets.hpp"
#include "latch_contract.hpp"
#include "lhd_kernel_internal.hpp"
#include "lhd_tool_inventory.hpp"
#include "node_util.hpp"

namespace lhd {
namespace {
namespace gu = livehd::graph_util;
namespace lc = livehd::latch_contract;
using Node = hhds::Occurrence_node;
using Pin = hhds::Occurrence_pin;

bool is_register(Ntype_op op) { return op == Ntype_op::Flop || op == Ntype_op::Fflop || op == Ntype_op::Latch; }

std::string_view active(bool high) { return high ? "high" : "low"; }
std::string_view edge_text(bool latch, bool positive) { return latch ? active(positive) : positive ? "posedge" : "negedge"; }

class Inventory : private Instance_names {
public:
  Inventory(const Tool_graphs& models, bool scopes) : scopes_(scopes) {
    for (const auto& model : models) {
      models_[model->get_gid()] = model.get();
    }
  }

  std::vector<Register_record> run(const Tool_graphs& roots) {
    std::vector<const hhds::Graph*> graphs;
    for (const auto& root : roots) {
      graphs.push_back(root.get());
    }
    const Control_nets controls(graphs);
    controls_ = &controls;
    // A library cell is one register whatever its body is; the registers of a
    // lowered array are its content.
    auto policy = [&](const hhds::Instance_site& site) {
      const auto node = site.base_node();
      return is_storage(node) || models_.contains(node.get_subnode_gid()) ? hhds::Instance_action::opaque : hhds::Instance_action::descend;
    };
    for (const auto& root : roots) {
      root_ = root.get();
      for (const auto& node : root->occurrences(policy).nodes()) {
        const auto op = gu::type_op_of(node.base_node());
        if (is_register(op)) {
          add_register(node, op);
        } else if (op == Ntype_op::Sub && !node.is_loop_subnode()) {
          if (const auto* cell = cell_of(node.base_node())) {
            add_cell(node, *cell);
          }
        }
      }
    }
    join_bits();
    std::ranges::stable_sort(records_, before_in_path, &Register_record::path);
    return std::move(records_);
  }

private:
  // What a definition says about its register, computed once.
  struct Traits {
    std::string_view kind;
    std::optional<int64_t> width, stages;
    std::string_view edge, reset, reset_active;
    std::string initial, src, name;
    std::optional<bool> enable;
    bool clock_inverted = false, reset_inverted = false;
  };
  // A cell of a --lib model: the ports behind the pins of its register.
  struct Cell {
    std::string_view name;
    Traits traits;
    std::optional<hhds::Port_id> clock, reset;
  };
  struct Net {
    std::string name, gate;
    bool inverted = false;
  };

  absl::flat_hash_map<hhds::Gid, hhds::Graph*> models_;
  bool scopes_ = false;
  const Control_nets* controls_ = nullptr;
  std::vector<Register_record> records_;
  absl::flat_hash_map<std::pair<hhds::Gid, uint64_t>, Traits> traits_;
  absl::flat_hash_map<hhds::Gid, std::optional<Cell>> cells_;
  absl::flat_hash_map<hhds::Gid, std::optional<lc::Icg_def_match>> gates_;
  absl::flat_hash_map<hhds::Gid, std::unique_ptr<lc::Design_clocks>> clocks_;
  absl::flat_hash_map<Pin, Net> clock_nets_, reset_nets_;

  static bool is_storage(const hhds::Node_class& site) {
    const auto body = site.get_subnode_gid() == hhds::Gid_invalid ? nullptr : site.get_subnode_graph();
    return body && body->get_input_node().attr(livehd::attrs::memory_module).has();
  }

  static bool constant(const hhds::Node_class& node, std::string_view sink, bool missing) {
    const auto pin = gu::get_driver_of_sink_name(node, sink);
    return pin.is_invalid() || !pin.is_const() ? missing : !gu::const_of(pin).is_known_false();
  }

  // ---- one definition --------------------------------------------------------

  // What the data of a register and an enable that can hold it read inside its definition.
  struct Cone {
    bool reset = false;  // a reset net
    bool self = false;   // the register, through logic
    bool hold = false;   // the register, through multiplexers only
    bool whole = true;   // the walk saw all of it
  };
  Cone cone_of(const hhds::Node_class& node, bool enabled) const {
    constexpr size_t limit = 64;
    Cone cone;
    std::vector<std::pair<hhds::Pin_class, bool>> pending;  // through multiplexers only
    absl::flat_hash_set<hhds::Pin_class> seen;
    const auto add = [&](const hhds::Pin_class& pin, bool selected) {
      if (!pin.is_invalid() && !pin.is_const() && seen.insert(pin).second) {
        pending.emplace_back(pin, selected);
      }
    };
    add(gu::get_driver_of_sink_name(node, "din"), true);
    if (enabled) {
      add(gu::get_driver_of_sink_name(node, "enable"), false);
    }
    for (size_t i = 0; i < pending.size(); ++i) {
      if (i == limit) {
        cone.whole = false;
        break;
      }
      const auto [pin, selected] = pending[i];
      cone.reset |= gu::bits_of(pin) == 1 && controls_->is_reset(pin);
      if (gu::is_graph_input_pin(pin)) {
        continue;
      }
      const auto driver = pin.get_master_node();
      if (driver == node) {
        cone.self = true;
        cone.hold |= selected;
        continue;
      }
      const auto op = gu::type_op_of(driver);
      if (!Ntype::is_comb(op)) {
        cone.whole &= op != Ntype_op::Sub;
        continue;
      }
      const bool choice = op == Ntype_op::Mux || op == Ntype_op::Hotmux;
      const bool wiring = choice || op == Ntype_op::Concat || op == Ntype_op::Get_mask || op == Ntype_op::Set_mask || op == Ntype_op::Sext;
      for (const auto& sink : driver.inp_sorted_pins()) {
        for (const auto& source : sink.get_driver_pins()) {
          add(source, selected && wiring && !(choice && sink.get_port_id() == 0));
        }
      }
    }
    return cone;
  }

  // The net a control comes from, across the buffers and inverters of the library.
  lc::Control_root control_net(const hhds::Pin_class& pin) const {
    auto root = lc::control_root(pin);
    for (int hops = 0; hops < 32 && !root.net.is_invalid() && !root.net.is_const() && !gu::is_graph_input_pin(root.net); ++hops) {
      const auto node = root.net.get_master_node();
      const auto through = gu::type_op_of(node) == Ntype_op::Sub ? repeated_input(node, root.net.get_port_id()) : std::nullopt;
      const auto sink = through ? node.try_get_sink_pin(through->first) : hhds::Pin_class{};
      const auto driver = sink.is_invalid() ? hhds::Pin_class{} : sink.get_driver_pin();
      if (driver.is_invalid()) {
        break;
      }
      auto next = lc::control_root(driver);
      next.inverted ^= root.inverted ^ through->second;
      root = next;
    }
    return root;
  }

  // Whether the logic behind a net is in a cell of the library.
  bool in_cell(const hhds::Pin_class& net) const {
    if (net.is_invalid() || net.is_const() || gu::is_graph_input_pin(net)) {
      return false;
    }
    const auto node = net.get_master_node();
    return gu::type_op_of(node) == Ntype_op::Sub && (model_of(node) != nullptr || !node.get_subnode_graph());
  }

  Traits describe(const hhds::Node_class& node, Ntype_op op, bool model) const {
    Traits t;
    t.kind = op == Ntype_op::Flop ? "flop" : op == Ntype_op::Latch ? "latch" : "fflop";
    t.name = gu::logical_hier_name(gu::default_instance_name(node));
    t.src = span_text(gu::source_span_of(node));
    if (const auto bits = gu::bits_of(node.get_driver_pin(0)); bits > 0) {
      t.width = bits;
    }
    if (op == Ntype_op::Fflop) {
      t.edge = "posedge";
      t.reset = "sync";
      t.reset_active = "high";
      t.enable = true;
      return t;
    }
    t.edge = edge_text(op == Ntype_op::Latch, constant(node, "posclk", true));
    if (op == Ntype_op::Flop) {
      if (const auto stages = gu::get_driver_of_sink_name(node, "pipe_min"); !stages.is_invalid() && stages.is_const()) {
        if (const auto& depth = gu::const_of(stages); depth.is_just_i64() && depth.to_just_i64() > 1) {
          t.stages = depth.to_just_i64();
        }
      }
    }
    if (const auto initial = gu::get_driver_of_sink_name(node, "initial"); initial.is_invalid()) {
      t.initial = "none";
    } else if (!initial.is_const()) {
      t.initial = "runtime";
    } else {
      // The stored bits: a signed and an unsigned spelling of one value are the same.
      const auto& value = gu::const_of(initial);
      t.initial = t.width ? value.get_mask_op(0, static_cast<int>(*t.width))->to_pyrope() : value.to_pyrope();
    }
    const auto reset = gu::get_driver_of_sink_name(node, "reset_pin");
    const bool has_reset = !reset.is_invalid() && !(reset.is_const() && gu::const_of(reset).is_known_false());
    if (has_reset) {
      t.reset = constant(node, "async", false) ? "async" : "sync";
      t.reset_active = active(!constant(node, "negreset", false));
    }
    if (op == Ntype_op::Latch) {
      t.reset = has_reset ? t.reset : "none";
      return t;
    }
    const auto enable = gu::get_driver_of_sink_name(node, "enable");
    bool has_enable = !enable.is_invalid() && !(enable.is_const() && !gu::const_of(enable).is_known_false());
    bool hidden = false;
    if (has_enable && has_reset) {
      const auto on = control_net(enable), clear = control_net(reset);
      if (!on.net.is_invalid() && on.net == clear.net && on.inverted != (clear.inverted != constant(node, "negreset", false))) {
        has_enable = false;  // it only says that the reset is not active
      } else {
        hidden = in_cell(on.net);  // it may say the same
      }
    }
    const bool holds = has_enable && !hidden;
    if (model) {  // its mapped data logic may hold it or reset it as well
      t.enable = holds ? std::optional{true} : std::nullopt;
      t.initial.clear();  // the cell may store the inverse
      return t;
    }
    const auto cone = cone_of(node, has_enable);
    if (!has_reset) {
      t.reset = cone.reset ? "logic" : cone.whole ? "none" : "";
    }
    t.enable = holds || cone.hold ? std::optional{true} : hidden || cone.self || !cone.whole ? std::nullopt : std::optional{false};
    return t;
  }

  const Traits& traits_of(const hhds::Node_class& node, Ntype_op op) {
    const auto [it, fresh] = traits_.try_emplace({node.get_graph()->get_gid(), static_cast<uint64_t>(node.get_debug_nid())});
    if (fresh) {
      it->second = describe(node, op, false);
    }
    return it->second;
  }

  hhds::Graph* model_of(const hhds::Node_class& site) const {
    const auto it = models_.find(site.get_subnode_gid());
    return it == models_.end() ? nullptr : it->second;
  }

  const std::optional<lc::Icg_def_match>& gate_of(hhds::Graph* graph) {
    const auto [it, fresh] = gates_.try_emplace(graph->get_gid());
    if (fresh) {
      it->second = lc::match_icg_def(graph);
    }
    return it->second;
  }

  const Cell* cell_of(const hhds::Node_class& site) {
    auto* model = model_of(site);
    if (model == nullptr) {
      return nullptr;
    }
    const auto [it, fresh] = cells_.try_emplace(model->get_gid());
    auto& cell = it->second;
    if (fresh) {
      int64_t width = 0;
      for (const auto& node : model->body().nodes()) {
        const auto op = gu::type_op_of(node);
        if (!is_register(op)) {
          continue;
        }
        if (!cell || op == Ntype_op::Flop) {
          width = (cell && cell->traits.kind == "flop" ? width : 0) + std::max(1, gu::bits_of(node.get_driver_pin(0)));
          cell = describe_cell(*model, node, op);
        }
      }
      if (cell) {
        cell->traits.width = width;
        if (const auto& gate = gate_of(model)) {
          cell->traits.kind = "clock-gate";
          cell->traits.width.reset();
          cell->traits.edge = {};
          cell->clock = gate->clk_in.get_port_id();
        }
      }
    }
    return cell ? &*cell : nullptr;
  }

  Cell describe_cell(const hhds::Graph& model, const hhds::Node_class& node, Ntype_op op) const {
    Cell cell;
    cell.name = model.get_name();
    cell.traits = describe(node, op, true);
    const auto port = [&](std::string_view sink, bool& inverted) -> std::optional<hhds::Port_id> {
      const auto pin = gu::get_driver_of_sink_name(node, sink);
      if (pin.is_invalid() || pin.is_const()) {
        return std::nullopt;
      }
      const auto root = lc::control_root(pin);
      inverted = root.inverted;
      return !root.net.is_invalid() && gu::is_graph_input_pin(root.net) ? std::optional{root.net.get_port_id()} : std::nullopt;
    };
    cell.clock = port(op == Ntype_op::Latch ? "enable" : "clock_pin", cell.traits.clock_inverted);
    cell.reset = port("reset_pin", cell.traits.reset_inverted);
    return cell;
  }

  // ---- nets ------------------------------------------------------------------

  static std::optional<Pin> driver_at(const Node& node, hhds::Port_id pid) {
    for (const auto& sink : node.inp_sorted_pins()) {
      if (sink.get_port_id() != pid) {
        continue;
      }
      std::optional<Pin> only;
      for (const auto& driver : sink.get_driver_pins()) {
        if (only) {
          return std::nullopt;
        }
        only = driver;
      }
      return only;
    }
    return std::nullopt;
  }

  // The input a buffer or an inverter of the library repeats.
  std::optional<std::pair<hhds::Port_id, bool>> repeated_input(const hhds::Node_class& site, hhds::Port_id output) const {
    auto* model = model_of(site);
    if (model == nullptr) {
      return std::nullopt;
    }
    const auto sink = model->get_output_node().try_get_sink_pin(output);
    const auto driver = sink.is_invalid() ? hhds::Pin_class{} : sink.get_driver_pin();
    if (driver.is_invalid() || driver.is_const()) {
      return std::nullopt;
    }
    const auto root = lc::control_root(driver);
    return !root.net.is_invalid() && gu::is_graph_input_pin(root.net) ? std::optional{std::pair{root.net.get_port_id(), root.inverted}} : std::nullopt;
  }

  // Follows a clock or a reset to the net it comes from, across wiring, buffers
  // and clock gates.
  Net trace(Pin pin) {
    Net net;
    const auto gated = [&] {
      if (net.gate.empty()) {
        net.gate = net_name(pin);
      }
    };
    for (int hops = 0; hops < 32; ++hops) {
      const auto root = lc::control_root(pin, /*stop_at_clock_cell=*/true);
      if (root.net.is_invalid()) {
        break;
      }
      net.inverted ^= root.inverted;
      pin = root.net;
      const auto base = pin.base_pin();
      if (base.is_const() || gu::is_graph_input_pin(base)) {
        break;
      }
      const auto node = pin.get_master_node();
      const auto op = gu::type_op_of(base.get_master_node());
      std::optional<Pin> next;
      if (op == Ntype_op::Clock_cell) {
        gated();
        net.inverted ^= constant(base.get_master_node(), "invert", false);
        next = driver_at(node, Ntype::get_sink_pid(op, "clk_ref"));
      } else if (op == Ntype_op::Sub) {
        if (const auto through = repeated_input(base.get_master_node(), base.get_port_id())) {
          net.inverted ^= through->second;
          next = driver_at(node, through->first);
        } else if (auto* model = model_of(base.get_master_node())) {
          if (const auto& gate = gate_of(model)) {
            gated();
            next = driver_at(node, gate->clk_in.get_port_id());
          }
        }
      } else if (op == Ntype_op::And || op == Ntype_op::Or) {
        if (const auto clock = gated_clock(base); !clock.is_invalid()) {
          for (const auto& sink : node.inp_sorted_pins()) {
            for (const auto& driver : sink.get_driver_pins()) {
              if (const auto operand = lc::control_root(driver, true).net; !next && !operand.is_invalid() && operand.base_pin() == clock) {
                next = driver;
              }
            }
          }
          gated();
        }
      }
      if (!next) {
        break;
      }
      pin = *next;
    }
    net.name = net_name(pin);
    return net;
  }

  // The clock operand of an inline gate.
  hhds::Pin_class gated_clock(const hhds::Pin_class& pin) {
    auto* graph = pin.get_graph();
    if (const auto& gate = gate_of(graph); gate && gate->out == pin) {
      return gate->clk_in;
    }
    auto& clocks = clocks_[graph->get_gid()];
    if (!clocks) {
      clocks = std::make_unique<lc::Design_clocks>(graph);
    }
    const auto cone = lc::resolve_icg(pin, *clocks);
    return cone ? cone->clock : hhds::Pin_class{};
  }

  const Net& net_of(absl::flat_hash_map<Pin, Net>& nets, const Pin& pin) {
    if (const auto it = nets.find(pin); it != nets.end()) {
      return it->second;
    }
    auto net = trace(pin);
    return nets.emplace(pin, std::move(net)).first->second;
  }

  // ---- records ---------------------------------------------------------------

  Register_record new_record(const Traits& t, const hhds::Graph* graph, const Steps& parent, const std::string& name, const std::optional<Pin>& clock,
                             const std::optional<Pin>& reset) {
    Register_record r;
    const auto [logical, physical] = path_name(parent);
    r.name = name;
    r.parent = in_root(logical);
    r.path = std::format("{}.{}", r.parent, name);
    if (physical != logical) {
      r.physical_path = std::format("{}.{}", in_root(physical), name);
    }
    r.module = graph->get_name();
    r.src = t.src;
    r.level = level_of(parent);
    r.kind = t.kind;
    r.width = t.width;
    r.stages = t.stages;
    r.initial = t.initial;
    r.enable = t.enable;
    r.reset = t.reset;
    bool clock_inverted = t.clock_inverted, reset_inverted = t.reset_inverted;
    if (clock) {
      const auto& net = net_of(clock_nets_, *clock);
      r.clock = net.name;
      r.gate = net.gate;
      clock_inverted ^= net.inverted;
    }
    if (!t.edge.empty()) {
      const bool latch = t.kind == "latch";
      r.edge = edge_text(latch, (t.edge == edge_text(latch, true)) != clock_inverted);
    }
    if (reset && !t.reset.empty()) {
      const auto& net = net_of(reset_nets_, *reset);
      r.reset_net = net.name;
      reset_inverted ^= net.inverted;
      r.reset_active = active((t.reset_active == "high") != reset_inverted);
    }
    if (scopes_) {
      r.scopes = scopes_of(parent, graph, name);
    }
    return r;
  }

  void add_register(const Node& node, Ntype_op op) {
    const auto base = node.base_node();
    const auto& t = traits_of(base, op);
    const auto driver = [&](std::string_view sink) { return driver_at(node, Ntype::get_sink_pid(op, sink)); };
    records_.push_back(
        new_record(t, base.get_graph(), steps_of(node.path()), t.name, driver(op == Ntype_op::Latch ? "enable" : "clock_pin"), driver("reset_pin")));
  }

  void add_cell(const Node& node, const Cell& cell) {
    const auto site = node.base_node();
    const auto name = gu::logical_hier_name(gu::default_instance_name(site));
    auto traits = cell.traits;
    traits.src = span_text(gu::source_span_of(site));
    auto r = new_record(traits, site.get_graph(), around(node), name, cell.clock ? driver_at(node, *cell.clock) : std::nullopt,
                        cell.reset ? driver_at(node, *cell.reset) : std::nullopt);
    r.cell = cell.name;
    r.members.push_back(name);
    records_.push_back(std::move(r));
  }

  // The bits a register was split into (core/bus_name.hpp): `x[0]`, `x[1]`, ... are `x`.
  void join_bits() {
    absl::flat_hash_set<std::pair<std::string, std::string>> whole;  // names that are taken
    for (const auto& r : records_) {
      if (!r.name.ends_with(']')) {
        whole.emplace(r.parent, r.name);
      }
    }
    absl::flat_hash_map<std::pair<std::string, std::string>, size_t> buses;
    std::vector<Register_record> joined;
    for (auto& r : records_) {
      const auto piece = r.width == 1 && r.kind != "clock-gate" ? livehd::bus_name::parse_register_piece(r.name) : std::nullopt;
      std::pair bus{r.parent, piece ? std::string{piece->base} : std::string{}};
      if (!piece || whole.contains(bus)) {
        joined.push_back(std::move(r));
        continue;
      }
      if (const auto [it, fresh] = buses.emplace(bus, joined.size()); !fresh) {
        merge(joined[it->second], r);
        continue;
      }
      const auto shorten = [removed = r.name.size() - bus.second.size()](std::string& text) { text.resize(text.size() - std::min(removed, text.size())); };
      shorten(r.path);
      shorten(r.physical_path);
      for (auto& scope : r.scopes) {
        shorten(scope.name);
      }
      if (r.members.empty()) {
        r.members.push_back(r.name);
      }
      r.initial.clear();  // of one bit
      r.name = bus.second;
      joined.push_back(std::move(r));
    }
    records_ = std::move(joined);
  }

  static void merge(Register_record& to, const Register_record& bit) {
    ++to.cells;
    ++*to.width;
    to.members.push_back(bit.members.empty() ? bit.name : bit.members.front());
    const auto same = [](std::string& a, const std::string& b) {
      if (a != b) {
        a = "mixed";
      }
    };
    same(to.cell, bit.cell);
    same(to.clock, bit.clock);
    same(to.edge, bit.edge);
    same(to.reset, bit.reset);
    same(to.reset_net, bit.reset_net);
    same(to.reset_active, bit.reset_active);
    if (to.gate.empty() != bit.gate.empty()) {
      to.gate = "mixed";
    }
    if (to.enable != bit.enable) {
      to.enable.reset();
    }
  }
};

std::string record_json(const Register_record& r) {
  Tool_json j;
  j.w.StartObject();
  j.field("t", std::string_view{"register"});
  j.number("schema_version", 1);
  j.field("path", r.path);
  j.field("physical_path", r.physical_path);
  j.field("module", r.module);
  j.field("name", r.name);
  j.field("src", r.src);
  j.field("kind", r.kind);
  j.field("cell", r.cell);
  j.number("cells", r.cells);
  j.field("width", r.width);
  j.field("stages", r.stages ? r.stages : std::optional<int64_t>{1});
  j.field("clock", r.clock);
  j.field("edge", r.edge);
  j.field("clock_gate", r.gate);
  j.field("reset", r.reset);
  j.field("reset_net", r.reset_net);
  j.field("reset_active", r.reset_active);
  j.field("initial", r.initial);
  j.field("enable", r.enable);
  j.w.EndObject();
  return j.buffer.GetString();
}

std::vector<std::string> table_row(const Register_record& r) {
  const auto known = [](std::string_view text) { return std::string{text.empty() ? "?" : text}; };
  auto reset = known(r.reset);
  if (!r.reset_net.empty()) {
    reset += std::format(" {}{}", r.reset_net, r.reset_active == "low" ? " low" : "");
  }
  return {r.path,        std::string(r.kind),           text_of(r.width), std::to_string(r.cells), known(r.clock),
          known(r.edge), r.gate.empty() ? "-" : r.gate, std::move(reset), known(r.initial),        !r.enable ? "?" : *r.enable ? "yes" : "no",
          known(r.src)};
}

bool is_number_field(std::string_view f) { return f == "width" || f == "cells" || f == "stages"; }
bool is_field(std::string_view f) {
  return is_number_field(f) || f == "path" || f == "physical_path" || f == "module" || f == "name" || f == "src" || f == "kind" || f == "cell" || f == "clock"
         || f == "edge" || f == "clock_gate" || f == "reset" || f == "reset_net" || f == "reset_active" || f == "initial" || f == "enable";
}
}  // namespace

std::vector<Register_record> register_inventory(const Options& opts, const Tool_graphs& roots, const Tool_graphs& models, bool scopes) {
  auto records = Inventory(models, scopes).run(roots);
  if (opts.tool_hier >= 0) {
    std::erase_if(records, [&](const Register_record& r) { return r.level > opts.tool_hier; });
  }
  return records;
}

const Tool_fields kTool_register_fields{is_field, is_number_field};

Tool_record register_filter_record(const Register_record& r) {
  const auto text = [](std::string_view value) { return value.empty() ? std::string{"nil"} : std::string{value}; };
  return Tool_record{
      .type = 'r',
      .ident = r.path,
      .cols = {{"path", r.path},
               {"physical_path", text(r.physical_path)},
               {"module", r.module},
               {"name", r.name},
               {"src", text(r.src)},
               {"kind", std::string(r.kind)},
               {"cell", text(r.cell)},
               {"clock", text(r.clock)},
               {"edge", text(r.edge)},
               {"clock_gate", text(r.gate)},
               {"reset", text(r.reset)},
               {"reset_net", text(r.reset_net)},
               {"reset_active", text(r.reset_active)},
               {"initial", text(r.initial)},
               {"enable", r.enable ? *r.enable ? "true" : "false" : "nil"},
               {"width", text_of(r.width, "nil")},
               {"cells", std::to_string(r.cells)},
               {"stages", text_of(r.stages, "1")}}
  };
}

void tool_register(Options& opts, Result& res, const std::vector<std::string>& args) {
  const auto input = tool_inventory_input(opts, res, args, "register", kTool_register_fields);
  if (res.status != "pass") {
    return;
  }
  auto records = register_inventory(opts, input.roots, load_cell_models(opts), /*scopes=*/false);
  std::erase_if(records, [&](const Register_record& r) { return tool_match_all(register_filter_record(r), input.filters) == opts.tool_invert; });
  const auto total = records.size();
  records.resize(std::min(total, tool_budget(opts)));

  std::string out;
  if (opts.diag_fmt == Diag_fmt::jsonl) {
    for (const auto& r : records) {
      out += record_json(r) + '\n';
    }
  } else {
    std::vector<std::vector<std::string>> rows{
        {"register", "kind", "width", "cells", "clock", "edge", "gate", "reset", "initial", "enable", "src"}
    };
    for (const auto& r : records) {
      rows.push_back(table_row(r));
    }
    out = tool_table(rows, "<<>><<<<<<<") + std::format("{} {}\n", total, total == 1 ? "register" : "registers");
  }
  std::fwrite(out.data(), 1, out.size(), stdout);
  std::fflush(stdout);
  if (total > records.size()) {
    std::print(stderr, "{} of {} registers listed; raise --max (0 = unlimited)\n", records.size(), total);
  }
}
}  // namespace lhd
