// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstdint>
#include <map>
#include <set>
#include <string>

#include "hhds/graph.hpp"
#include "inou/lefdef/physical.hpp"

namespace livehd::placement {
struct Options;
struct Physical_size {
  uint64_t cells = 0;
  double area_um2 = 0;
  uint64_t tree_cells = 0;  // reset/rail tree buffers, outside cells and area_um2
  double tree_um2 = 0;
  // Buffers of the physical clock tree, outside cells and area_um2 too: a tree that delays the clock of many registers would
  // otherwise leave no allowance for the repeaters of the signals.
  uint64_t clock_cells = 0;
  double clock_um2 = 0;
  // Tie cells, a subset of cells and area_um2. Placement mints them for the constant pins it finds (one per pin, or
  // per group of neighbouring pins of a macro), after the baseline is taken: they are not timing growth and are never
  // charged, or a design with many constant pins has no allowance left before repair starts.
  uint64_t constant_cells = 0;
  double constant_um2 = 0;
  double macro_um2 = 0;  // hard macros, outside area_um2
  uint64_t charged_cells() const { return cells - constant_cells; }
};
// Standard-cell inventory. The area of the macros is tallied apart: it adds to what repeaters may use (repeater_fraction) and to
// no other growth.
// Reset tree buffers (reset_tree.hpp) are structural fanout
// restructuring, not growth: they count no cell, and their area is tallied
// apart so that only what upsizing adds above the master they were minted
// with (Growth_budget::tree_master_um2) is charged.
// Replacements apply to every occurrence of the named definition, including
// nested/shared colors. Master overrides are private resize proposals.
using Master_changes = std::map<uint64_t, std::string>;
Physical_size physical_size(hhds::Graph& source, const physical::Technology& technology, hhds::Graph* replacement = nullptr, const Master_changes& masters = {},
                            const std::set<std::string>* constant_masters = nullptr);
struct Growth_budget {
  Physical_size baseline;
  double fraction = .03;
  double sizing_share = 0.6;  // see sizing_growth_share
  // Extra allowance (a fraction of the baseline, like `fraction`) that only the electrical tree sweep may use while
  // `electrical` is set: max_transition/max_capacitance fixes are not timing growth, and on a design whose
  // timing-driven repair has already spent `fraction` they would otherwise find no room at all (litepci: 476 drivers
  // with 1-6 ns slews left unbuffered). synth.place.growth.electrical.
  double electrical_fraction = 0.3;
  bool electrical = false;
  // With what the macros add. The wires between and around them are as long as the core is wide, and the standard cells of a design
  // that is mostly memories say little about how many repeaters those need.
  [[nodiscard]] double repeater_fraction() const {
    const double logic = baseline.area_um2 - baseline.constant_um2;
    return electrical_fraction + (logic > 0 ? fraction * baseline.macro_um2 / logic : 0.0);
  }
  [[nodiscard]] double extra() const { return electrical ? repeater_fraction() : 0.0; }
  uint64_t rejected = 0;
  double tree_master_um2 = 0;       // the area of the master trees mint (placement sets it; 0: unknown)
  std::set<std::string> constants;  // tie-cell masters: every measurement against this budget names them
  // The area charged against the budget: the cells that are not tie cells, plus tree-buffer growth.
  double charged_area(const Physical_size& candidate) const;
  // `share` scales the allowance: gate sizing is admitted against sizing_growth_share of it, so it cannot spend the
  // whole budget before buffer trees reach the high-fanout nets (eyeriss: 0.07 um2 left for a 271-load net).
  bool allows(const Physical_size& candidate, double share = 1.0) const;
  // Whether it is charged more cells or more area than `other`.
  bool charges_more(const Physical_size& candidate, const Physical_size& other) const;
};
// The default part of the growth allowance gate sizing may use (Growth_budget::sizing_share, synth.place.growth.sizing_share);
// buffer insertion may use all of it.
inline constexpr double sizing_growth_share = 0.6;
void initialize_growth_budget(hhds::Graph& source, Options& options);
bool growth_admissible(hhds::Graph& source, const Options& options, hhds::Graph* replacement = nullptr, const Master_changes& masters = {});
void require_growth_budget(hhds::Graph& source, const Options& options);
std::string growth_budget_report(hhds::Graph& source, const Options& options);
}  // namespace livehd::placement
