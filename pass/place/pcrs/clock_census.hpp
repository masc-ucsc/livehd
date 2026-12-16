// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <map>
#include <string>

namespace hhds {
class Graph;
}

namespace livehd::pcrs {
// Structural clock domains and RTL feedback from the mapped hierarchy, before placement.
std::string clock_census(hhds::Graph& top, const std::string& liberty_text);
// Join direct output witnesses from a census and the fixed seed. Missing witnesses never rename a cell.
std::map<std::string, std::string> fixed_output_names(const std::string& report, const std::string& seed);
}  // namespace livehd::pcrs
