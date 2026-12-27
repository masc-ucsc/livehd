// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include "option_text.hpp"
#include "query.hpp"

namespace livehd::lec {

// formal.lec.valid_outputs: comma-separated `payload:valid` output pairs
// (Lec_options::valid_outputs). An item without ':' is ignored.
inline std::vector<std::pair<std::string, std::string>> parse_valid_outputs(std::string_view spec) {
  std::vector<std::pair<std::string, std::string>> out;
  while (!spec.empty()) {
    const auto comma = spec.find(',');
    auto item = spec.substr(0, comma);
    spec = comma == std::string_view::npos ? std::string_view{} : spec.substr(comma + 1);
    while (!item.empty() && item.front() == ' ') {
      item.remove_prefix(1);
    }
    while (!item.empty() && item.back() == ' ') {
      item.remove_suffix(1);
    }
    const auto colon = item.find(':');
    if (colon == std::string_view::npos || colon == 0 || colon + 1 == item.size()) {
      continue;
    }
    out.emplace_back(std::string(item.substr(0, colon)), std::string(item.substr(colon + 1)));
  }
  return out;
}

// Each entry point supplies its label lookup and its existing integer and Boolean conversions.
inline Lec_options parse_formal_options(const auto& label, const auto& integer, const auto& boolean) {
  Lec_options o;
  o.engine = label("engine", "auto");
  o.solver = label("solver", "cvc5");
  o.portfolio = label("portfolio", "auto");
  o.assume_check = boolean(label("assume_check", "true"));
  o.bound = integer(label("bound", "6"));
  o.work_budget = integer(label("work_budget", "120"));
  o.witness = boolean(label("witness", "true"));
  o.phase = label("phase", "after_reset");
  o.reset_cycles = integer(label("reset_cycles", "2"));
  o.reset = label("reset", "");
  o.partitions = integer(label("partitions", "4"));
  o.split = label("split", "auto");
  str_tools::append_csv_names(o.ignore_memory, label("ignore_memory", ""));
  return o;
}

// formal.lec.second_reset: a check of the reset (formal.phase=full) includes a second one. `lhd lec` needs it before it loads the
// designs, which is before the other comparison options are read.
inline bool parse_second_reset(const Lec_options& o, const auto& label, const auto& boolean) {
  const auto second_reset = label("second_reset", "auto");
  return second_reset == "auto" ? o.phase == "full" : boolean(second_reset);
}

inline void parse_comparison_options(Lec_options& o, const auto& label, const auto& integer, const auto& boolean) {
  o.gold_x = label("gold_x", "ignore");
  o.impl_x = label("impl_x", "zero");
  o.second_reset = parse_second_reset(o, label, boolean);
  o.decompose = label("decompose", "auto");
  o.cones = label("cones", "auto");
  o.conelimit = integer(label("conelimit", "10000"));
  o.phase_sched = boolean(label("phase_sched", "true"));
  o.int_blast = label("int_blast", "auto");
  o.box_seq = label("box_model", "seq") != "uf";
  o.semdiff = lec_canon_semdiff(label("semdiff", "structural"));
  o.profile = label("profile", "internal");
  str_tools::append_csv_names(o.collapse, label("collapse", ""));
  str_tools::append_csv_names(o.trust, label("trust", ""));
  o.valid_qualified = boolean(label("valid_qualified", "true"));
  o.valid_outputs = parse_valid_outputs(label("valid_outputs", ""));
  const auto guards = label("state_guards", "");
  o.state_guards = parse_valid_outputs(guards);
  if (!guards.empty() && o.state_guards.size() != 1 + static_cast<size_t>(std::ranges::count(guards, ','))) {
    o.state_guards.emplace_back();  // surface malformed pairs in lec_options_range_error
  }
}

inline bool engine_is_forced(const Lec_options& o) { return o.engine != "auto" || o.portfolio != "auto"; }

}  // namespace livehd::lec
