// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstddef>
#include <map>
#include <string>
#include <vector>

namespace livehd::placement {
inline constexpr size_t density_min_cells = 2000;
struct Density_color {
  std::string id, home;
  size_t cells = 0;  // zero excludes macros and unmeasured colors
  double area = 0, density = 0, pressure = 0;
};
struct Density_group {
  std::vector<int> colors;  // indices in the original color vector
  size_t cells = 0;
  double pressure = 0;  // cell-weighted mean
};

// Grow connected samples of at least 2,000 cells inside each home.
std::vector<Density_group> density_groups(const std::vector<Density_color>& colors, const std::map<std::vector<int>, unsigned>& shared);

// Changed densities only. Conserve the sum of area / density within each
// home, or across all homes if the next floorplan may move their boundaries.
std::map<std::string, double> density_proposal(const std::vector<Density_color>& colors, const std::vector<Density_group>& groups, bool across_homes);
}  // namespace livehd::placement
