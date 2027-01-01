// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstddef>
#include <map>
#include <span>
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
// A positive headroom uses normalized GR pressure and caps both sides of
// each exchange. Earlier learning probes have no measured local capacity.
std::map<std::string, double> density_proposal(const std::vector<Density_color>& colors, const std::vector<Density_group>& groups, bool across_homes,
                                               double headroom = 0);
// Stratify each connected group by color. A trial reuses the same component
// names for all candidate step sizes and for the winning step's validation.
size_t density_sample_size(size_t cells);
struct Density_prediction {
  std::map<std::string, double> targets;
  std::map<std::string, double> step;  // reservation limit selected per home, zero keeps its control
};
Density_prediction predict_density(const std::vector<Density_color>& colors, const std::vector<Density_group>& groups, std::span<const double> pressure);
}  // namespace livehd::placement
