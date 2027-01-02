// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>

#include "inou/lefdef/physical.hpp"
#include "pass/liberty/liberty_dff.hpp"

namespace livehd::liberty::timing {
struct Library;
struct Pin;
}

namespace livehd::routing {
class Row_pin_access;
}

namespace livehd::placement {
// Load ceiling for a routed signal stage, constrained by both Liberty
// capacitance and the first transition limit reached on any driving arc.
std::optional<double> plan_load_limit_ff(const liberty::timing::Pin& output);

// The output followed by all the inputs of a clock buffer, inverter or gate.
std::string clock_cell_refusal(const physical::Technology&, const routing::Row_pin_access&, const std::string& master, std::span<const std::string_view> pins);

// Match the whole Liberty inventory before choosing a gate family or a drive strength.
std::set<std::string> physical_icgs(const physical::Technology& tech, std::span<const liberty::Icg_cell> gates, std::string_view route_layers);

struct Technology {
  std::vector<std::string> lefs;
  std::string liberty_path;
  std::array<std::string, 2> tie_masters;
  physical::Technology lef;
  liberty::Cell_library cells;
  uint64_t content_hash = 0;
  Technology(const std::vector<std::string>& paths, const std::string& lib, const std::array<std::string, 2>& ties = {});
  void check_clock_sinks(const std::map<std::string, std::string>& instances, std::string extra_liberty) const;
  // The clock inputs of every hard macro that has a timing model, by master. `cells` holds only the standard cells, and a
  // macro's LEF need not mark its clock pin, so its Liberty model is the source for the clock roles (add_clock_pins).
  std::map<std::string, std::set<std::string>> macro_clock_pins(std::string extra_liberty) const;
  std::shared_ptr<const liberty::timing::Library> clock_library(std::string extra_liberty = {}) const;

private:
  mutable std::mutex clock_library_mutex_;
  mutable std::map<std::string, std::shared_ptr<const liberty::timing::Library>> clock_libraries_;
};
}  // namespace livehd::placement
