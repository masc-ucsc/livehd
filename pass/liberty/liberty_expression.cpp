// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "liberty_expression.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <format>
#include <stdexcept>

#include "scanner.hpp"

namespace livehd::liberty {
namespace {
using View = std::string_view;
bool   letter(char c) { return c == '_' || std::isalpha(static_cast<unsigned char>(c)); }
bool   word(char c) { return letter(c) || std::isdigit(static_cast<unsigned char>(c)); }
size_t word_end(View text, size_t i) {
  while (i < text.size() && word(text[i])) {
    ++i;
  }
  return i;
}
size_t after_string(View text, size_t i) {
  auto end = quoted_end(text, i);
  return end == text.npos ? text.size() : end + 1;
}
// Complex attribute payloads (especially quoted lookup tables) are opaque.
size_t after_args(View text, size_t i) {
  size_t depth = 1;
  while (++i < text.size()) {
    if (text[i] == '"') {
      i = after_string(text, i) - 1;
    } else if (text[i] == '(') {
      ++depth;
    } else if (text[i] == ')' && --depth == 0) {
      return i + 1;
    } else if (text[i] == '/') {
      auto next = skip_blank(text, i);
      if (next > i) {
        i = next - 1;
      }
    }
  }
  return text.size();
}
// Simple attribute types in the Liberty CMOS schema. Pin rail names and
// Boolean attributes live in a different namespace from arithmetic variables.
bool numeric_key(View group, View key) {
  if (key == "process" || key == "temperature" || key == "voltage") {
    return group == "operating_conditions";
  }
  if (key.starts_with("k_volt_") || key.starts_with("k_process_") || key.starts_with("k_temp_")) {
    return group == "library" || group == "scaling_factors";
  }
  static constexpr View names[] = {"address_width",
                                   "area",
                                   "area_coefficient",
                                   "bit_from",
                                   "bit_to",
                                   "bit_width",
                                   "capacitance",
                                   "cell_leakage_power",
                                   "constraint",
                                   "constraint_high",
                                   "constraint_low",
                                   "curve_id",
                                   "default_cell_failure_rate",
                                   "default_cell_leakage_power",
                                   "default_edge_rate_breakpoint_f0",
                                   "default_edge_rate_breakpoint_f1",
                                   "default_edge_rate_breakpoint_r0",
                                   "default_edge_rate_breakpoint_r1",
                                   "default_fall_delay_intercept",
                                   "default_fall_pin_resistance",
                                   "default_fanout_load",
                                   "default_hold_coefficient",
                                   "default_inout_pin_cap",
                                   "default_inout_pin_fall_res",
                                   "default_inout_pin_rise_res",
                                   "default_input_pin_cap",
                                   "default_intrinsic_fall",
                                   "default_intrinsic_rise",
                                   "default_leakage_power_density",
                                   "default_max_capacitance",
                                   "default_max_fanout",
                                   "default_max_transition",
                                   "default_max_utilization",
                                   "default_output_pin_cap",
                                   "default_output_pin_fall_res",
                                   "default_output_pin_rise_res",
                                   "default_output_threshold_pct_fall",
                                   "default_output_threshold_pct_rise",
                                   "default_rc_fall_coefficient",
                                   "default_rc_rise_coefficient",
                                   "default_reference_capacitance",
                                   "default_rise_delay_intercept",
                                   "default_rise_pin_resistance",
                                   "default_setup_coefficient",
                                   "default_slope_fall",
                                   "default_slope_rise",
                                   "default_wire_load_area",
                                   "default_wire_load_capacitance",
                                   "default_wire_load_resistance",
                                   "drive_current",
                                   "duty_cycle",
                                   "edge_rate_breakpoint_f0",
                                   "edge_rate_breakpoint_f1",
                                   "edge_rate_breakpoint_r0",
                                   "edge_rate_breakpoint_r1",
                                   "edge_rate_fall",
                                   "edge_rate_load_fall",
                                   "edge_rate_load_rise",
                                   "edge_rate_rise",
                                   "edge_rate_sensitivity_f0",
                                   "edge_rate_sensitivity_f1",
                                   "edge_rate_sensitivity_r0",
                                   "edge_rate_sensitivity_r1",
                                   "em_temp_degradation_factor",
                                   "failure_rate",
                                   "fall_capacitance",
                                   "fall_current_slope_after_threshold",
                                   "fall_current_slope_before_threshold",
                                   "fall_resistance",
                                   "fall_time_after_threshold",
                                   "fall_time_before_threshold",
                                   "fanout_load",
                                   "faster_factor",
                                   "fpga_bridge_inputs",
                                   "fpga_max_degen_input_size",
                                   "fpga_min_degen_input_size",
                                   "height_coefficient",
                                   "high",
                                   "hold_coefficient",
                                   "input_high_value",
                                   "input_low_value",
                                   "input_threshold_pct_fall",
                                   "input_threshold_pct_rise",
                                   "interdependence_id",
                                   "intrinsic_fall",
                                   "intrinsic_rise",
                                   "key_bit",
                                   "key_seed",
                                   "key_version",
                                   "low",
                                   "lsi_pad_fall",
                                   "lsi_pad_rise",
                                   "lsi_rounding_cutoff",
                                   "lsi_rounding_digit",
                                   "max_capacitance",
                                   "max_fanout",
                                   "max_input_noise_width",
                                   "max_time_borrow",
                                   "max_transition",
                                   "miller_cap_fall",
                                   "miller_cap_rise",
                                   "min_capacitance",
                                   "min_fanout",
                                   "min_input_noise_width",
                                   "min_period",
                                   "min_pulse_width_high",
                                   "min_pulse_width_low",
                                   "min_transition",
                                   "nom_process",
                                   "nom_temperature",
                                   "nom_voltage",
                                   "output_threshold_pct_fall",
                                   "output_threshold_pct_rise",
                                   "parameter1",
                                   "parameter2",
                                   "parameter3",
                                   "parameter4",
                                   "parameter5",
                                   "pulling_current",
                                   "pulling_resistance",
                                   "reference_capacitance",
                                   "reference_time",
                                   "resistance",
                                   "rise_capacitance",
                                   "rise_current_slope_after_threshold",
                                   "rise_current_slope_before_threshold",
                                   "rise_resistance",
                                   "rise_time_after_threshold",
                                   "rise_time_before_threshold",
                                   "setup_coefficient",
                                   "slew_derate_from_library",
                                   "slew_lower_threshold_pct_fall",
                                   "slew_lower_threshold_pct_rise",
                                   "slew_upper_threshold_pct_fall",
                                   "slew_upper_threshold_pct_rise",
                                   "slope",
                                   "slope_fall",
                                   "slope_rise",
                                   "slower_factor",
                                   "steady_state_resistance_above_high",
                                   "steady_state_resistance_below_low",
                                   "steady_state_resistance_float_max",
                                   "steady_state_resistance_float_min",
                                   "steady_state_resistance_high",
                                   "steady_state_resistance_high_max",
                                   "steady_state_resistance_high_min",
                                   "steady_state_resistance_low",
                                   "steady_state_resistance_low_max",
                                   "steady_state_resistance_low_min",
                                   "switching_interval",
                                   "threshold",
                                   "total_track_area",
                                   "tracks",
                                   "value",
                                   "width_coefficient",
                                   "word_width"};
  static_assert(std::ranges::is_sorted(names));
  return std::ranges::binary_search(names, key);
}

struct Value {
  double number   = 0;
  bool   symbolic = false;
};

// A rail in a voltage-range formula is bound by the consuming operating condition.
// Substitute explicit variables there, but retain the original rail expression.
template <class Lookup>
struct Expression {
  View                                 text, key;
  size_t                               pos;
  Lookup                               lookup;
  bool                                 voltage_range;
  bool                                 compound = false;
  std::vector<std::pair<View, double>> substitutions;
  [[noreturn]] void fail(std::string reason) const { throw std::invalid_argument(std::format("Liberty '{}': {}", key, reason)); }
  Value             operand(unsigned depth) {
    if (depth > 256) {
      fail("expression nested too deeply");
    }
    pos = skip_blank(text, pos);
    if (pos >= text.size()) {
      fail("missing operand");
    }
    const auto begin = pos;
    const char c     = text[pos];
    if (c == '-' || c == '+') {
      ++pos;
      if (pos == text.size() || (!std::isdigit(static_cast<unsigned char>(text[pos])) && text[pos] != '.')) {
        compound = true;
      }
      auto value = operand(depth + 1);
      if (c == '-') {
        value.number = -value.number;
      }
      return value;
    }
    if (c == '(') {
      compound = true;
      ++pos;
      auto value = parse(0, depth + 1);
      pos        = skip_blank(text, pos);
      if (pos == text.size() || text[pos++] != ')') {
        fail("expected ')'");
      }
      return value;
    }
    if (letter(c)) {
      compound  = true;
      pos       = word_end(text, pos);
      auto name = text.substr(begin, pos - begin);
      if (auto v = lookup(name)) {
        if (voltage_range) {
          substitutions.emplace_back(name, *v);
        }
        return {*v};
      }
      if (voltage_range && (name == "VDD" || name == "VSS" || name == "VCC")) {
        return {.symbolic = true};
      }
      fail(std::format("undefined variable '{}'", name));
    }
    double value;
    auto [end, ec] = std::from_chars(text.data() + pos, text.data() + text.size(), value);
    if (ec != std::errc{} || !std::isfinite(value)) {
      fail("expected a finite number or variable");
    }
    pos = end - text.data();
    return {value};
  }
  Value parse(int minimum, unsigned depth) {
    auto left = operand(depth);
    for (;;) {
      auto op_pos = skip_blank(text, pos);
      if (op_pos == text.size()) {
        return left;
      }
      char op   = text[op_pos];
      int  prec = op == '+' || op == '-' ? 1 : op == '*' || op == '/' ? 2 : -1;
      if (prec < minimum) {
        return left;
      }
      compound   = true;
      pos        = op_pos + 1;
      auto right = parse(prec + 1, depth + 1);
      if (op == '/' && !right.symbolic && right.number == 0) {
        fail("division by zero");
      }
      left.symbolic |= right.symbolic;
      if (!left.symbolic) {
        switch (op) {
          case '+': left.number += right.number; break;
          case '-': left.number -= right.number; break;
          case '*': left.number *= right.number; break;
          default : left.number /= right.number; break;
        }
        if (!std::isfinite(left.number)) {
          fail("non-finite result");
        }
      }
    }
  }
};
View define_argument(View arg) {
  auto start = skip_blank(arg, 0);
  if (start == arg.size()) {
    return {};
  }
  if (arg[start] == '"') {
    const auto end = quoted_end(arg, start);
    return end == arg.npos ? View{} : arg.substr(start + 1, end - start - 1);
  }
  return arg.substr(start, word_end(arg, start) - start);
}
}  // namespace

bool voltage_level_attribute(View group, View key) {
  return (group == "input_voltage" && (key == "vil" || key == "vih" || key == "vimin" || key == "vimax"))
         || (group == "output_voltage" && (key == "vol" || key == "voh" || key == "vomin" || key == "vomax"));
}

void Liberty_expressions::enter(View group) { scopes_.push_back({.group = std::string(group)}); }
void Liberty_expressions::leave() {
  if (scopes_.size() > 1) {
    scopes_.pop_back();
  }
}

std::optional<std::string> Liberty_expressions::rewrite(View text) {
  std::optional<std::string> result;
  size_t                     copied  = 0;
  auto                       replace = [&](size_t first, size_t last, View with) {
    if (!result) {
      result.emplace();
    }
    result->append(text.substr(copied, first - copied)).append(with);
    copied = last;
  };
  auto lookup = [&](View name) -> std::optional<double> {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
      if (auto v = it->variables.find(name); v != it->variables.end()) {
        return v->second;
      }
    }
    return {};
  };
  for (size_t i = 0; (i = skip_blank(text, i)) < text.size();) {
    size_t start = i;
    if (text[i] == '"') {
      i = after_string(text, i);
      continue;
    }
    if (text[i] == '}') {
      leave();
      ++i;
      continue;
    }
    if (text[i] == '{') {
      enter({});
      ++i;
      continue;
    }
    if (!letter(text[i])) {
      ++i;
      continue;
    }
    i        = word_end(text, i);
    View key = text.substr(start, i - start);
    i        = skip_blank(text, i);
    if (i == text.size()) {
      break;
    }
    if (text[i] == '(') {
      size_t open = i;
      i           = after_args(text, i);
      if (key == "define" && i > open + 1) {
        View args = text.substr(open + 1, i - open - 2);
        auto a = args.find(','), b = args.rfind(',');
        if (a != b) {
          const auto type                                                       = define_argument(args.substr(b + 1));
          const auto group                                                      = define_argument(args.substr(a + 1, b - a - 1));
          const auto name                                                       = define_argument(args.substr(0, a));
          scopes_.back().defined_types[{std::string(group), std::string(name)}] = type == "integer" ? Attribute_type::integer
                                                                                  : type == "float" ? Attribute_type::floating
                                                                                                    : Attribute_type::opaque;
        }
      }
      i = skip_blank(text, i);
      if (i < text.size() && text[i] == '{') {
        enter(key);
        ++i;
      }
      continue;
    }
    bool assign = text[i] == '=';
    if (!assign && text[i] != ':') {
      continue;
    }
    ++i;
    bool range   = !assign && voltage_level_attribute(scopes_.back().group, key);
    bool numeric = assign || range || numeric_key(scopes_.back().group, key);
    bool integer = false;
    if (!assign && !range) {
      for (auto scope = scopes_.rbegin(); scope != scopes_.rend(); ++scope) {
        if (scope->defined_types.empty()) {
          continue;
        }
        if (const auto def = scope->defined_types.find({scopes_.back().group, std::string(key)});
            def != scope->defined_types.end()) {
          numeric = def->second != Attribute_type::opaque;
          integer = def->second == Attribute_type::integer;
          break;
        }
      }
    }
    if (!numeric) {
      // A string/enum/Boolean attribute may itself contain '=', identifiers or parentheses.
      const auto begin = skip_blank(text, i);
      for (i = begin; i < text.size() && text[i] != ';' && text[i] != '}' && text[i] != '\n';) {
        if (letter(text[i])) {
          const auto end  = word_end(text, i);
          const auto next = skip_blank(text, end);
          if (i != begin && next < text.size() && (text[next] == ':' || text[next] == '=' || text[next] == '(')) {
            break;
          }
          i = end;
          continue;
        }
        if (text[i] == '"') {
          i = after_string(text, i);
          break;
        }
        if (text[i] == '/') {
          auto next = skip_blank(text, i);
          if (next > i) {
            i = next;
            continue;
          }
        }
        ++i;
      }
      continue;
    }
    const size_t begin  = skip_blank(text, i);
    const bool   quoted = begin < text.size() && text[begin] == '"';
    const size_t close  = quoted ? quoted_end(text, begin) : text.size();
    if (close == text.npos) {
      throw std::invalid_argument(std::format("Liberty '{}': unterminated quoted value", key));
    }
    const size_t first = quoted ? begin + 1 : begin;
    Expression   expr{text.substr(0, close), key, first, lookup, range};
    auto         value = expr.parse(0, 0);
    if (integer && value.number != std::trunc(value.number)) {
      expr.fail("expected an integer result");
    }
    if (quoted && skip_blank(expr.text, expr.pos) != expr.text.size()) {
      expr.fail("trailing text in numeric value");
    }
    size_t end     = quoted ? close + 1 : expr.pos;
    i              = skip_blank(text, end);
    bool semicolon = i < text.size() && text[i] == ';';
    if (!semicolon && (assign || (i < text.size() && text[i] != '}'))) {
      // Several production libraries omit a simple attribute's semicolon.
      auto next = skip_blank(text, word_end(text, i));
      if (assign || i == text.size() || !letter(text[i]) || next == text.size()
          || (text[next] != ':' && text[next] != '(' && text[next] != '=')) {
        expr.fail("unexpected token after expression");
      }
    }
    if (assign) {
      scopes_.back().variables[std::string(key)] = value.number;
      replace(start, ++i, "");
    } else if (value.symbolic) {
      for (const auto& [name, v] : expr.substitutions) {
        auto at = static_cast<size_t>(name.data() - text.data());
        replace(at, at + name.size(), std::format("({})", v));
      }
    } else if (expr.compound) {
      replace(begin, end, std::format("{}", value.number));
    }
  }
  if (result) {
    result->append(text.substr(copied));
  }
  return result;
}
}  // namespace livehd::liberty
