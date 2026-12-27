// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
// Placement fixtures of place_test.
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "inou/lefdef/physical.hpp"
#include "place.hpp"

namespace livehd::placement {
// Fixtures for the independent plain/H2D/ECO paths pin their original controls.
inline Options plain_options() {
  Options o;
  o.optimization_pending = true;  // These fixtures exercise the legacy final-placement paths.
  o.fp_place = false;
  o.fp_auto = false;  // legacy synth.place.fp=false; fp=auto is the Options default
  o.fp_pin_adjust = o.macro_pin_adjust = false;
  o.final_cells = false;
  o.route_handoff = false;
  o.macro_legalize_cells = true;
  o.macro_snap = false;
  o.macro_align_weight = 0;
  o.macro_align_global = false;
  o.utilization = .5;
  o.density = .8;
  o.halo_x = o.halo_y = 0;
  o.iterations = 500;
  o.bins = 32;
  o.scale_macro_density = o.exact_macro_density = o.adaptive_density = o.routability = false;
  o.macro_overlap_weight = o.macro_jitter = 0;
  o.schedule_iterations = o.io_iterations = 0;
  // The pre-2026-11 macro_plan flow (pass/place/README.md): the macro competition features are on by default now.
  o.macro_edge_snap.reset();
  o.macro_dead_space.reset();
  o.macro_refine_rounds = 0;
  o.macro_anchor.enabled = false;
  return o;
}

// A macro "ram" with one pin at its left side and one at its right side.
inline std::vector<std::string> lefs_with_ram(const std::filesystem::path& root, double width, double height) {
  std::filesystem::create_directories(root);
  std::ofstream(root / "ram.lef") << std::format(R"(VERSION 5.8 ;
MACRO ram
 CLASS BLOCK ; ORIGIN 0 0 ; SIZE {0} BY {1} ; SYMMETRY X Y ;
 PIN A
  DIRECTION INPUT ; PORT LAYER M4 ; RECT 0 0.972 0.024 0.996 ; END
 END A
 PIN Y
  DIRECTION OUTPUT ; PORT LAYER M4 ; RECT {2} 0.972 {0} 0.996 ; END
 END Y
END ram
END LIBRARY
)",
                                                 width, height, width - .024);
  return {"tech/lhdfake2n/base/tech.lef", "tech/lhdfake2n/base/cells.lef", (root / "ram.lef").string()};
}

// HPWL in microns from LEF pin geometry in each component's final
// orientation (pin shape 0's center, the point the placer reads), independent
// of the placer's own pin offsets.
inline double lef_hpwl_um(const physical::Technology& tech, const physical::Floorplan& fp) {
  std::map<std::string, const physical::Component*> components;
  std::map<std::string, const physical::Terminal*> terminals;
  for (const auto& c : fp.components) {
    components.emplace(c.name, &c);
  }
  for (const auto& t : fp.terminals) {
    terminals.emplace(t.name, &t);
  }
  double total = 0;
  for (const auto& net : fp.nets) {
    if (net.connections.size() < 2) {
      continue;
    }
    double xl = INFINITY, yl = INFINITY, xh = -INFINITY, yh = -INFINITY;
    for (const auto& [instance, pin] : net.connections) {
      double x = 0, y = 0;
      if (instance == "PIN") {
        x = terminals.at(pin)->x;
        y = terminals.at(pin)->y;
      } else {
        const auto& c = *components.at(instance);
        const auto& m = tech.macros.at(c.macro);
        const auto [ox, oy] = physical::oriented_center(m, m.pins.at(pin).shapes.front().rect, c.place.orientation);
        x = c.place.x + ox * tech.dbu;
        y = c.place.y + oy * tech.dbu;
      }
      xl = std::min(xl, x);
      xh = std::max(xh, x);
      yl = std::min(yl, y);
      yh = std::max(yh, y);
    }
    total += xh - xl + yh - yl;
  }
  return total / tech.dbu;
}
}  // namespace livehd::placement
