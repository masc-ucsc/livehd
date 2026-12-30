// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "cell_types.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <map>
#include <stdexcept>

#include "pass/liberty/clock_function.hpp"
#include "pass/liberty/nldm.hpp"

namespace livehd::timing::fast {
namespace lt = liberty::timing;
namespace {
constexpr float infinity = std::numeric_limits<float>::infinity();

Variable convert(lt::Variable variable) {
  switch (variable) {
    case lt::Variable::none            : return Variable::none;
    case lt::Variable::input_slew      : return Variable::input_slew;
    case lt::Variable::output_load     : return Variable::output_load;
    case lt::Variable::related_slew    : return Variable::related_slew;
    case lt::Variable::constrained_slew: return Variable::constrained_slew;
  }
  throw std::invalid_argument("invalid NLDM variable");
}
Direction direction_of(const std::string& text) {
  if (text == "output") {
    return Direction::output;
  }
  if (text == "inout") {
    return Direction::inout;
  }
  if (text == "internal") {
    return Direction::internal;
  }
  return Direction::input;
}
std::string key_of(const lt::Arc& arc) { return arc.related_pin + '|' + arc.type + '|' + arc.when; }

// Mapping and LEC use the first library. A second set of delays can
// describe the same implementation only if the cell logic agrees.
std::string model_difference(const lt::Cell& reference, const lt::Cell& other, const std::vector<std::string>& inputs) {
  if (reference.gate_style != other.gate_style || reference.memory != other.memory || reference.sequential != other.sequential
      || reference.latch != other.latch) {
    return "cell kind";
  }
  if (reference.state_groups.size() != other.state_groups.size()) {
    return "storage groups";
  }
  const auto equivalent = [&](const std::string& a, const std::string& b) {
    if (a == b) {
      return true;
    }
    // An unrecognized expression in both views is not evidence of equivalence.
    const auto truth = liberty::function_truth(a, inputs);
    return truth && truth == liberty::function_truth(b, inputs);
  };
  for (size_t i = 0; i < reference.state_groups.size(); ++i) {
    const auto& a = reference.state_groups[i];
    const auto& b = other.state_groups[i];
    if (a.kind != b.kind || a.arguments != b.arguments || a.attributes.size() != b.attributes.size()) {
      return a.kind;
    }
    for (const auto& [key, values] : a.attributes) {
      const auto it = b.attributes.find(key);
      if (it == b.attributes.end()) {
        return a.kind + "." + key;
      }
      const bool equation = key == "next_state" || key == "data_in" || key == "clocked_on" || key == "enable" || key == "clear" || key == "preset";
      if (values != it->second && !(equation && values.size() == 1 && it->second.size() == 1 && equivalent(values[0], it->second[0]))) {
        return a.kind + "." + key;
      }
    }
  }
  if (reference.pins.size() != other.pins.size()) {
    return "pin count";
  }
  for (const auto& [name, a] : reference.pins) {
    const auto found = other.pins.find(name);
    if (found == other.pins.end()) {
      return "missing pin " + name;
    }
    const auto& b = found->second;
    if (a.direction != b.direction || a.clock != b.clock || a.gate_clock != b.gate_clock || a.gate_enable != b.gate_enable || a.gate_test != b.gate_test
        || a.gate_output != b.gate_output || a.three_state != b.three_state) {
      return name + " pin role";
    }
    if (!equivalent(a.function, b.function) || !equivalent(a.state_function, b.state_function) || !equivalent(a.three_state_function, b.three_state_function)) {
      return name + " function";
    }
  }
  return {};
}

struct Classified {
  Arc_kind kind = Arc_kind::ignored;
  const char* why = nullptr;  // a reason worth a diagnostic; null for arcs that are simply not setup/hold/delay
};
Classified classify(const std::string& type) {
  if (type == "combinational" || type == "combinational_rise" || type == "combinational_fall" || type == "three_state_enable"
      || type == "three_state_disable") {
    return {Arc_kind::combinational, nullptr};
  }
  // An asynchronous assertion is not a synchronous data launch. ORFS uses
  // OpenSTA's default disabled preset/clear propagation; recovery and removal
  // at those same pins remain endpoint checks.
  if (type == "clear" || type == "preset") {
    return {Arc_kind::ignored, nullptr};
  }
  if (type == "rising_edge" || type == "falling_edge") {
    return {Arc_kind::launch, nullptr};
  }
  if (type == "setup_rising" || type == "recovery_rising" || type == "setup_falling" || type == "recovery_falling") {
    return {Arc_kind::setup, nullptr};
  }
  if (type == "hold_rising" || type == "removal_rising" || type == "hold_falling" || type == "removal_falling") {
    return {Arc_kind::hold, nullptr};
  }
  return {Arc_kind::ignored, nullptr};  // min_pulse_width, minimum_period, nochange, skew, ...
}
}  // namespace

uint32_t Cell_types::add_axis(const std::vector<double>& values) {
  if (values.empty()) {
    return no_index;
  }
  std::string key(values.size() * sizeof(float), '\0');
  for (size_t i = 0; i < values.size(); ++i) {
    const auto value = static_cast<float>(values[i]);
    std::memcpy(key.data() + i * sizeof(float), &value, sizeof(float));
  }
  if (const auto found = axis_by_content_.find(key); found != axis_by_content_.end()) {
    return found->second;
  }
  const auto id = static_cast<uint32_t>(axes_.size());
  axes_.push_back({static_cast<uint32_t>(axis_values_.size()), static_cast<uint32_t>(values.size())});
  for (const auto value : values) {
    axis_values_.push_back(static_cast<float>(value));
  }
  axis_by_content_.emplace(std::move(key), id);
  return id;
}

uint32_t Cell_types::add_table(const lt::Table& table) {
  Pooled_table pooled;
  pooled.x_axis = add_axis(table.x);
  pooled.y_axis = add_axis(table.y);
  pooled.x_var = convert(table.x_variable);
  pooled.y_var = convert(table.y_variable);
  pooled.nx = static_cast<uint16_t>(std::max<size_t>(1, table.x.size()));
  pooled.ny = static_cast<uint16_t>(std::max<size_t>(1, table.y.size()));
  if (table.values.size() != static_cast<size_t>(pooled.nx) * pooled.ny) {
    throw std::invalid_argument("invalid NLDM table dimensions");
  }
  pooled.values = static_cast<uint32_t>(values_.size());
  for (const auto value : table.values) {
    values_.push_back(static_cast<float>(value));
  }
  tables_.push_back(pooled);
  return static_cast<uint32_t>(tables_.size() - 1);
}

std::string Timing_model::key() const {
  return std::string(default_arcs ? " default_arcs" : "") + (effective_load ? " effective_load" : "") + (opposite_credit ? " opposite_credit" : "");
}

Cell_types Cell_types::build(std::span<const lt::Library* const> corners, std::span<const std::string> names, const Timing_model& model) {
  if (corners.empty() || corners.size() != names.size()) {
    throw std::invalid_argument("Cell_types::build needs one name per corner and at least one corner");
  }
  Cell_types types;
  types.model_ = model;
  types.corner_names_.assign(names.begin(), names.end());
  const size_t count = corners.size();
  for (const auto* library : corners) {
    const auto& t = library->default_thresholds;
    Slew_measure m;
    m.lower = static_cast<float>(t.lower[0]);
    m.upper = static_cast<float>(t.upper[0]);
    m.middle = static_cast<float>(t.output[0]);
    m.derate = t.slew_derate > 0 ? static_cast<float>(t.slew_derate) : 1.f;
    if (!(m.lower > 0 && m.upper > m.lower && m.upper < 1 && m.middle > 0 && m.middle < 1)) {
      m = Slew_measure{};
    }
    types.slew_measure_.push_back(m);
  }

  // The two port types come first, so that a primary input or output is a cell like any other.
  const auto add_port_type = [&](const char* type_name, const char* pin_name, Direction direction) {
    Type type;
    type.name = type_name;
    type.first_pin = static_cast<uint32_t>(types.pins_.size());
    type.pin_count = 1;
    types.pins_.push_back({pin_name, direction, false});
    types.pin_first_arc_.push_back(0);
    types.pin_arc_count_.push_back(0);
    types.types_.push_back(std::move(type));
    types.caps_.insert(types.caps_.end(), count * 2, Pin_cap{});
    types.max_cap_.insert(types.max_cap_.end(), count, infinity);
    types.max_tran_.insert(types.max_tran_.end(), count, infinity);
  };
  add_port_type("$input", "o", Direction::output);
  add_port_type("$output", "i", Direction::input);

  for (const auto& [cell_name, reference] : corners[0]->cells) {
    // The same cell in every other corner (or null).
    std::vector<const lt::Cell*> cell(count, nullptr);
    cell[0] = &reference;
    for (size_t k = 1; k < count; ++k) {
      if (const auto found = corners[k]->cells.find(cell_name); found != corners[k]->cells.end()) {
        cell[k] = &found->second;
      } else {
        types.diagnostics_.push_back(
            std::format("cell {} is not in corner {}: that corner uses {}", cell_name, types.corner_names_[k], types.corner_names_[0]));
      }
    }

    Type type;
    type.name = cell_name;
    type.area = static_cast<float>(reference.area);
    type.first_pin = static_cast<uint32_t>(types.pins_.size());
    type.first_arc = static_cast<uint32_t>(types.arcs_.size());
    type.sequential = reference.sequential;
    type.latch = reference.latch;
    type.memory = reference.memory;
    type.clock_gate = reference.clock_gate;
    if (type.clock_gate && std::ranges::all_of(cell, [&](const auto* view) { return view && view->gate_style == reference.gate_style; })) {
      if (reference.gate_style.starts_with("latch_posedge")) {
        type.gate_capture_edges = 1;
      } else if (reference.gate_style.starts_with("latch_negedge")) {
        type.gate_capture_edges = 2;
      }
    }

    // Pins, in the reference corner's order, with their capacitances and limits per corner.
    std::map<std::string, uint16_t> local;
    for (const auto& [pin_name, pin] : reference.pins) {
      local.emplace(pin_name, static_cast<uint16_t>(local.size()));
      const bool state_clock = pin.direction == "input" && std::ranges::any_of(reference.state_clocks, [&](const auto& expr) {
                                 const auto truth = liberty::function_truth(expr, {pin_name});
                                 return truth == 0xaaaaaaaaaaaaaaaaULL || truth == 0x5555555555555555ULL;
                               });
      types.pins_.push_back({pin_name, direction_of(pin.direction), pin.clock || state_clock});
      types.pins_.back().gate_control = pin.gate_enable || pin.gate_test;
      types.pin_first_arc_.push_back(0);  // set with the arcs below
      types.pin_arc_count_.push_back(0);
      for (size_t k = 0; k < count; ++k) {
        const lt::Pin* in_corner = &pin;
        if (cell[k] != nullptr) {
          if (const auto found = cell[k]->pins.find(pin_name); found != cell[k]->pins.end()) {
            in_corner = &found->second;
          }
        }
        for (unsigned t = 0; t < 2; ++t) {
          const auto nominal = in_corner->capacitance_ff[t].value_or(0);
          const auto range = in_corner->capacitance_range_ff[t].value_or(std::array{nominal, nominal});
          types.caps_.push_back({static_cast<float>(nominal), static_cast<float>(range[0]), static_cast<float>(range[1])});
          types.pin_ranges_ |= range[0] < nominal;
        }
        types.max_cap_.push_back(in_corner->max_capacitance_ff ? static_cast<float>(*in_corner->max_capacitance_ff) : infinity);
        types.max_tran_.push_back(in_corner->max_transition_ps ? static_cast<float>(*in_corner->max_transition_ps) : infinity);
        // A missing corner cannot borrow a pulse check from the first one.
        if (!cell[k] || !cell[k]->pins.contains(pin_name)) {
          continue;
        }
        const auto slot = types.max_tran_.size() - 1;
        for (unsigned t = 0; t < 2; ++t) {
          if (const auto limit = in_corner->min_pulse_ps[t]) {
            types.pulse_[slot].scalar[t] = static_cast<float>(*limit);
          }
        }
        for (const auto& arc : in_corner->arcs) {
          if (arc.type != "min_pulse_width") {
            continue;
          }
          auto& pulse = types.pulse_[slot];
          if (arc.related_pin != pin_name || !arc.when.empty() || !arc.unsupported.empty() || (!arc.constraint[0] && !arc.constraint[1])) {
            pulse.supported = false;
            continue;
          }
          for (unsigned t = 0; t < 2; ++t) {
            if (const auto& table = arc.constraint[t]) {
              if (table->x_variable == lt::Variable::output_load || table->y_variable == lt::Variable::output_load) {
                pulse.supported = false;
              } else {
                pulse.tables[t].push_back(types.add_table(*table));
              }
            }
          }
        }
      }
    }
    type.pin_count = static_cast<uint16_t>(local.size());

    std::vector<std::string> inputs, outputs;
    for (const auto& [pin, desc] : reference.pins) {
      if (desc.direction == "input") {
        inputs.push_back(pin);
      }
      if (desc.direction == "output" && !desc.three_state) {
        outputs.push_back(pin);
      }
    }
    for (size_t k = 1; k < count; ++k) {
      const auto difference = cell[k] ? model_difference(reference, *cell[k], inputs) : "missing cell";
      if (!difference.empty()) {
        types.model_conflicts_.emplace(static_cast<uint32_t>(types.types_.size()),
                                       std::format("inconsistent Liberty model for {} ({}) in {} relative to {}", cell_name, difference, names[k], names[0]));
        break;
      }
    }
    if (inputs.size() <= 6) {
      for (const auto& name : inputs) {
        type.logic_inputs.push_back(local.at(name));
      }
      if (!reference.sequential && !reference.memory && !reference.latch) {
        for (const auto& name : outputs) {
          const auto truth = liberty::function_truth(reference.pins.at(name).function, inputs);
          types.pins_[type.first_pin + local.at(name)].function = truth;
          if (truth == 0 || truth == ~uint64_t{0}) {
            type.constant_outputs.push_back(local.at(name));
          }
        }
      }
    }
    if (!reference.sequential && !reference.memory && !reference.latch && inputs.size() <= 9) {
      for (const auto& name : outputs) {
        auto& out = types.pins_[type.first_pin + local.at(name)];
        // The compact truth table ends at six variables. Evaluate the parsed function
        // of a wider gate only once per type, including both cofactors of each input.
        const size_t rows = size_t{1} << inputs.size();
        std::array<uint8_t, 512> values{};
        if (out.function) {
          for (size_t i = 0; i < rows; ++i) {
            values[i] = (*out.function >> i) & 1U;
          }
        } else if (const auto tree = liberty::function_tree(reference.pins.at(name).function, inputs)) {
          std::vector<uint8_t> bits(tree->nodes.size());
          for (size_t i = 0; i < rows; ++i) {
            size_t index = 0;
            for (const auto& n : tree->nodes) {
              using Op = liberty::Function_node::Op;
              switch (n.op) {
                case Op::zero: bits[index] = 0; break;
                case Op::one : bits[index] = 1; break;
                case Op::pin : bits[index] = (i >> n.a) & 1U; break;
                case Op::inv : bits[index] = !bits[n.a]; break;
                case Op::and2: bits[index] = bits[n.a] & bits[n.b]; break;
                case Op::or2 : bits[index] = bits[n.a] | bits[n.b]; break;
                case Op::xor2: bits[index] = bits[n.a] ^ bits[n.b]; break;
              }
              ++index;
            }
            values[i] = bits[tree->root];
          }
        } else {
          continue;
        }
        out.support.emplace();
        for (size_t j = 0; j < inputs.size(); ++j) {
          for (size_t i = 0; i < rows; ++i) {
            if (values[i] != values[i ^ (size_t{1} << j)]) {
              out.support->push_back(local.at(inputs[j]));
              break;
            }
          }
        }
        if (out.support->size() == 1) {
          out.identity = values[0] == 0;
          out.inverting = !out.identity;
        }
      }
    }
    constexpr uint64_t positive = 0xaaaaaaaaaaaaaaaaULL, negative = ~positive;
    if (type.sequential && !type.clock_gate && !reference.storage_state.empty()) {
      for (const auto& ck : inputs) {
        const auto sampling = liberty::function_truth(reference.storage_clock, {ck});
        if (sampling != positive && sampling != negative) {
          continue;
        }
        for (const auto& data : inputs) {
          const auto next = liberty::function_truth(reference.storage_data, {data});
          if (ck == data || (next != positive && next != negative)) {
            continue;
          }
          for (const auto& q : outputs) {
            const auto& function = reference.pins.at(q).function;
            const auto primary = liberty::function_truth(function, {reference.storage_state});
            const auto complement = liberty::function_truth(function, {reference.storage_state_inv});
            if (primary != positive && primary != negative && complement != positive && complement != negative) {
              continue;
            }
            const bool inverted = (next == negative) ^ (primary == negative || complement == positive);
            types.pins_[type.first_pin + local.at(q)].negative_state = inverted;
            if (type.clock_shape.output != no_index && inverted) {
              continue;
            }
            type.clock_shape = {
                type.latch ? liberty::Clock_cell_kind::latch : liberty::Clock_cell_kind::flip_flop,
                local.at(q),
                {local.at(ck), local.at(data)},
                sampling == negative,
                {},
                inverted
            };
          }
        }
      }
    } else if (!type.sequential && !type.clock_gate && outputs.size() == 1) {
      const auto& q = outputs.front();
      const auto& function = reference.pins.at(q).function;
      if (inputs.size() == 1) {
        const auto truth = liberty::function_truth(function, inputs);
        if (truth == positive || truth == negative) {
          type.clock_shape = {liberty::Clock_cell_kind::wire, local.at(q), {local.at(inputs.front())}, truth == negative, {}};
        }
      } else if (auto form = liberty::clock_gate_form(function, inputs)) {
        auto& shape = type.clock_shape;
        shape = {liberty::Clock_cell_kind::gate, local.at(q), {}, form->active_output, std::move(form->levels)};
        for (const auto& input : inputs) {
          shape.inputs.push_back(local.at(input));
        }
      }
    }

    // The caps above were pushed pin by pin, corner by corner: [pin][corner][transition], as pin_cap reads them.
    // Arcs: the arcs of a pin are the timing groups on it; a check sits on its constrained pin.
    size_t arcs_of_type = 0;
    for (const auto& [pin_name, pin] : reference.pins) {
      const auto pin_slot = type.first_pin + local.at(pin_name);
      types.pin_first_arc_[pin_slot] = static_cast<uint32_t>(types.arcs_.size());
      std::map<std::string, uint16_t> roles;
      std::map<std::string, unsigned> ordinal;  // among the arcs of this pin with the same key
      for (const auto& arc : pin.arcs) {
        const auto key = key_of(arc);
        const auto nth = ordinal[key]++;
        Arc entry;
        entry.role = roles.try_emplace(arc.type, roles.size()).first->second;
        entry.to = local.at(pin_name);
        const auto related = local.find(arc.related_pin);
        const auto sort = classify(arc.type);
        entry.kind = sort.kind;
        if (sort.kind == Arc_kind::ignored && sort.why == nullptr) {
          // Pulse checks are stored per corner above. Other checks such as minimum_period do not propagate timing.
          continue;
        }
        if (!arc.unsupported.empty()) {
          entry.kind = Arc_kind::ignored;
          types.diagnostics_.push_back(
              std::format("{}: arc {} -> {} ({}) uses an unsupported model: {}", cell_name, arc.related_pin, pin_name, arc.type, arc.unsupported.front()));
        } else if (related == local.end()) {
          entry.kind = Arc_kind::ignored;
          types.diagnostics_.push_back(std::format("{}: arc {} -> {} relates to a pin the cell does not have", cell_name, arc.related_pin, pin_name));
        } else if (sort.why != nullptr) {
          types.diagnostics_.push_back(std::format("{}: arc {} -> {} ({}) is not timed: {}", cell_name, arc.related_pin, pin_name, arc.type, sort.why));
        }
        if (entry.kind == Arc_kind::ignored) {
          ++types.ignored_arcs_;
          continue;
        }
        entry.falling = arc.type == "falling_edge" || arc.type.ends_with("_falling");
        type.falling_clock |= entry.falling;
        entry.from = related->second;
        entry.sense = arc.sense == lt::Sense::positive ? Sense::positive : arc.sense == lt::Sense::negative ? Sense::negative : Sense::non_unate;
        if (!arc.when.empty()) {
          entry.when = static_cast<uint32_t>(types.conditions_.size());
          types.conditions_.push_back(arc.when);
          type.conditional = true;
          auto truth = liberty::function_truth(arc.when, inputs);
          types.condition_truths_.push_back(truth);
          if (!truth) {
            types.diagnostics_.push_back(std::format("{}: unevaluated timing condition {}", cell_name, arc.when));
          }
        }
        entry.tables = static_cast<uint32_t>(types.arc_tables_.size());
        for (size_t k = 0; k < count; ++k) {
          // The matching arc of corner k: the same key, the same ordinal.
          const lt::Arc* match = k == 0 ? &arc : nullptr;
          if (cell[k] != nullptr && k != 0) {
            if (const auto found = cell[k]->pins.find(pin_name); found != cell[k]->pins.end()) {
              unsigned seen = 0;
              for (const auto& candidate : found->second.arcs) {
                if (key_of(candidate) == key && seen++ == nth) {
                  match = &candidate;
                  break;
                }
              }
            }
          }
          if (match == nullptr || !match->unsupported.empty()) {
            if (cell[k] != nullptr) {
              types.diagnostics_.push_back(std::format("{}: arc {} -> {} is not usable in corner {}: that corner uses {}", cell_name, arc.related_pin, pin_name,
                                                       types.corner_names_[k], types.corner_names_[0]));
            }
            if (k < 32) {
              entry.borrowed_corners |= 1u << k;
            }
            match = &arc;
          }
          const std::array<const std::array<std::optional<lt::Table>, 2>*, 3> groups{&match->delay, &match->slew, &match->constraint};
          for (const auto* group : groups) {
            for (unsigned t = 0; t < 2; ++t) {
              types.arc_tables_.push_back((*group)[t] ? types.add_table(*(*group)[t]) : no_index);
            }
          }
        }
        types.arcs_.push_back(entry);
        ++arcs_of_type;
        ++types.pin_arc_count_[pin_slot];
      }
    }
    type.arc_count = static_cast<uint16_t>(arcs_of_type);
    if (type.conditional) {
      // The conditions per timed pair of pins, so that a wide cell with hundreds of arcs is read once.
      std::map<std::tuple<uint16_t, uint16_t, uint16_t>, Conditions> conditions;
      const std::span arcs(types.arcs_.begin() + type.first_arc, type.arc_count);
      for (const auto& arc : arcs) {
        if (arc.when != no_index) {
          conditions[{arc.from, arc.to, arc.role}].add(types.condition_truths_[arc.when]);
        }
      }
      for (auto& arc : arcs) {
        if (arc.when != no_index) {
          const auto& truth = types.condition_truths_[arc.when];
          arc.open = !truth || *truth != 0;
        } else if (const auto found = conditions.find({arc.from, arc.to, arc.role}); found != conditions.end()) {
          arc.open = found->second.leave_default(model.default_arcs);
        }
      }
    }
    if (type.clock_shape.kind == liberty::Clock_cell_kind::latch && !type.clock_gate) {
      const auto& shape = type.clock_shape;
      bool data = false, gate = false, closing = false;
      for (uint32_t a = type.first_arc; a < type.first_arc + type.arc_count; ++a) {
        const auto& arc = types.arcs_[a];
        data |= arc.to == shape.output && arc.from == shape.inputs[1] && arc.kind == Arc_kind::combinational;
        gate |= arc.to == shape.output && arc.from == shape.inputs[0] && arc.kind == Arc_kind::launch && arc.falling == shape.polarity;
        closing |= arc.from == shape.inputs[0] && arc.to == shape.inputs[1] && arc.kind == Arc_kind::setup && arc.falling != shape.polarity;
      }
      type.characterized_latch = data && gate && closing;
      type.falling_clock |= type.characterized_latch;
      if (type.characterized_latch) {
        for (uint32_t a = type.first_arc; a < type.first_arc + type.arc_count; ++a) {
          auto& arc = types.arcs_[a];
          arc.latch_data = arc.kind == Arc_kind::combinational && arc.from == shape.inputs[1] && arc.to == shape.output;
        }
      }
    }
    if (type.clock_gate) {
      for (uint32_t a = type.first_arc; a < type.first_arc + type.arc_count; ++a) {
        const auto& arc = types.arcs_[a];
        if (arc.kind == Arc_kind::combinational && types.pins_[type.first_pin + arc.from].clock
            && types.pins_[type.first_pin + arc.to].direction == Direction::output) {
          type.characterized_gate = true;
          break;
        }
      }
    }
    // Liberty supplies the paths of a memory macro. A write setup/hold check is
    // an endpoint, while an asynchronous read is a combinational address/data
    // arc. Storage introduces no implicit path back to a write input.
    if (type.memory) {
      for (uint32_t a = type.first_arc; a < type.first_arc + type.arc_count; ++a) {
        const auto& arc = types.arcs_[a];
        type.characterized_memory |= arc.kind != Arc_kind::ignored;
        // A synchronous memory arc identifies its clock even when the pin omits "clock : true".
        if (arc.kind == Arc_kind::setup || arc.kind == Arc_kind::hold || arc.kind == Arc_kind::launch) {
          auto& related = types.pins_[type.first_pin + arc.from];
          if (related.direction == Direction::input) {
            related.clock = true;
          }
        }
      }
    }
    types.by_name_.emplace(cell_name, static_cast<uint32_t>(types.types_.size()));
    types.types_.push_back(std::move(type));
  }
  types.index_arcs();
  return types;
}

bool Cell_types::arc_timed(uint32_t type, const Arc& arc, uint64_t rows) const {
  if (arc.when != no_index) {
    const auto& truth = condition_truths_[arc.when];
    return !truth || (*truth & rows) != 0;
  }
  Conditions conditions{.rows = rows};
  for (const auto& peer : arcs_into(type, arc.to)) {
    if (peer.when != no_index && peer.from == arc.from && peer.role == arc.role) {
      conditions.add(condition_truths_[peer.when]);
    }
  }
  return conditions.leave_default(model_.default_arcs);
}

std::string_view Cell_types::model_conflict(std::span<const uint32_t> cell_types) const {
  if (!model_conflicts_.empty()) {
    for (auto type : cell_types) {
      if (auto it = model_conflicts_.find(type); it != model_conflicts_.end()) {
        return it->second;
      }
    }
  }
  return {};
}

uint32_t Cell_types::find(std::string_view cell) const {
  const auto found = by_name_.find(std::string(cell));
  return found == by_name_.end() ? no_index : found->second;
}

uint32_t Cell_types::find_pin(uint32_t type, std::string_view pin_name) const {
  const auto& entry = types_[type];
  for (uint32_t i = 0; i < entry.pin_count; ++i) {
    if (pins_[entry.first_pin + i].name == pin_name) {
      return i;
    }
  }
  return no_index;
}

float Cell_types::coordinate(Variable variable, const Query& query) {
  switch (variable) {
    case Variable::none            : return 0;
    case Variable::input_slew      : return query.input_slew;
    case Variable::output_load     : return query.output_load;
    case Variable::related_slew    : return query.related_slew;
    case Variable::constrained_slew: return query.constrained_slew;
  }
  return 0;
}

float Cell_types::lookup(uint32_t id, const Query& query) const {
  const auto& table = tables_[id];
  const auto axis = [&](uint32_t index) -> std::span<const float> {
    if (index == no_index) {
      return {};
    }
    const auto& entry = axes_[index];
    return {axis_values_.data() + entry.offset, entry.size};
  };
  const auto x = axis(table.x_axis);
  const auto y = axis(table.y_axis);
  const auto count = std::max<size_t>(1, x.size()) * std::max<size_t>(1, y.size());
  return liberty::timing::nldm_interpolate<float>(x, y, {values_.data() + table.values, count}, coordinate(table.x_var, query), coordinate(table.y_var, query));
}

std::pair<float, float> Cell_types::drive(const Arc& arc, float slew, float load, unsigned edge) const {
  float delay = 0, out = 0;
  for (unsigned t = edge == both_edges ? 0 : edge; t < 2; ++t) {
    const Query q{slew, load, 0.f, 0.f};
    if (const auto id = table(arc, 0, 0, t); id != no_index) {
      delay = std::max(delay, lookup(id, q));
    }
    if (const auto id = table(arc, 0, 1, t); id != no_index) {
      out = std::max(out, lookup(id, q));
    }
    if (edge != both_edges) {
      break;
    }
  }
  return {delay, out};
}

namespace {
// The last point of a growing axis at or below a value that still has one behind it. The axes are short: comparing with all
// points costs less than a wrong guess of the processor about where to stop.
uint32_t point_below(const float* axis, uint32_t points, float value) {
  uint32_t low = 0;
  for (uint32_t i = 1; i + 1 < points; ++i) {
    low += axis[i] <= value;
  }
  return low;
}
}  // namespace

void Cell_types::Load_curve::find_line(float load) {
  constexpr float inf = std::numeric_limits<float>::infinity();
  const auto at = [this](uint32_t i) {
    const float* value = values_ + i * step_;
    return value[0] + part_ * (value[next_] - value[0]);
  };
  const auto low = point_below(loads_, points_, load);
  // The first and the last line go on beyond the table.
  from_ = low == 0 ? -inf : loads_[low];
  to_ = low + 2 < points_ ? loads_[low + 1] : inf;
  value_ = at(low);
  if (points_ > 1) {
    start_ = loads_[low];
    slope_ = (at(low + 1) - value_) / (loads_[low + 1] - start_);
  }
}

Cell_types::Load_curve Cell_types::at_slew(uint32_t id, float input_slew) const {
  const auto& table = tables_[id];
  Load_curve curve;
  curve.values_ = values_.data() + table.values;
  const auto side = [&](uint32_t index, Variable variable, uint32_t step) {
    if (index == no_index || axes_[index].size < 2) {
      return;
    }
    const auto points = axes_[index].size;
    const float* axis = axis_values_.data() + axes_[index].offset;
    if (variable == Variable::output_load) {
      curve.loads_ = axis;
      curve.points_ = points;
      curve.step_ = step;
      return;
    }
    const float at = variable == Variable::input_slew && std::isfinite(input_slew) ? std::max(input_slew, 0.f) : 0.f;
    const auto low = point_below(axis, points, at);
    curve.values_ += low * step;
    curve.next_ = step;
    curve.part_ = (at - axis[low]) / (axis[low + 1] - axis[low]);
  };
  side(table.x_axis, table.x_var, table.ny);
  side(table.y_axis, table.y_var, 1);
  return curve;
}

void Cell_types::index_arcs() {
  for (uint32_t t = 0; t < types_.size(); ++t) {
    const auto all = arcs(t);
    for (uint16_t p = 0; p < types_[t].pin_count; ++p) {
      const auto link = [&](By_pin<Link>& list, uint16_t to, Arc_kind kind) {
        const auto begin = list.items.begin() + list.first.back();
        auto at = std::find_if(begin, list.items.end(), [&](const Link& l) { return l.pin == to; });
        if (at == list.items.end()) {
          at = list.items.insert(at, {.pin = to});
        }
        at->combinational += kind == Arc_kind::combinational;
        at->timed += kind == Arc_kind::combinational || kind == Arc_kind::launch;
      };
      for (size_t a = 0; a < all.size(); ++a) {
        if (all[a].from == p) {
          leaving_.items.push_back(static_cast<uint16_t>(a));
          link(links_from_, all[a].to, all[a].kind);
        }
        if (all[a].to == p) {
          link(links_into_, all[a].from, all[a].kind);
        }
      }
      leaving_.first.push_back(static_cast<uint32_t>(leaving_.items.size()));
      links_from_.first.push_back(static_cast<uint32_t>(links_from_.items.size()));
      links_into_.first.push_back(static_cast<uint32_t>(links_into_.items.size()));
    }
  }
}

size_t Cell_types::bytes() const {
  const auto of = [](const auto& vector) { return vector.capacity() * sizeof(typename std::decay_t<decltype(vector)>::value_type); };
  size_t total = of(types_) + of(pins_) + of(arcs_) + of(arc_tables_) + of(caps_) + of(max_cap_) + of(max_tran_) + of(tables_) + of(axes_) + of(axis_values_)
                 + of(values_) + of(condition_truths_) + of(leaving_.first) + of(leaving_.items) + of(links_from_.first) + of(links_from_.items)
                 + of(links_into_.first) + of(links_into_.items);
  for (const auto& type : types_) {
    total += type.name.capacity() + of(type.logic_inputs) + of(type.constant_outputs);
  }
  for (const auto& pin : pins_) {
    total += pin.name.capacity();
    if (pin.support) {
      total += of(*pin.support);
    }
  }
  for (const auto& entry : pulse_) {
    total += sizeof(entry) + of(entry.second.tables[0]) + of(entry.second.tables[1]);
  }
  return total;
}

}  // namespace livehd::timing::fast
