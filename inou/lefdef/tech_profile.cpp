// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "tech_profile.hpp"

#include <algorithm>
#include <stdexcept>

namespace livehd::physical {
namespace {
// ASAP7 7.5-track R library, following the pinned ORFS platform scripts.
Tech_profile asap7() {
  Tech_profile p;
  p.name          = "asap7";
  p.detect_sites  = {"asap7sc7p5t"};
  p.detect_macros = {"TAPCELL_ASAP7_75t_R"};
  // ORFS fb65d5b, flow/platforms/asap7/openRoad/make_tracks.tcl. In particular M2 has
  // seven separate Y patterns per row, and M3's track centers differ from the LEF OFFSET.
  p.routing_grids = {
      {"Pad", .116, .080, .116, .080},
      { "M9", .116, .080, .116, .080},
      { "M8", .116, .080, .116, .080},
      { "M7", .016, .064, .016, .064},
      { "M6", .012, .048, .016, .064},
      { "M5", .012, .048, .012, .048},
      { "M4", .009, .036, .012, .048},
      { "M3", .009, .036, .009, .036},
  };
  for (double y : {.045, .081, .117, .153, .189, .225, .270}) {
    p.routing_grids.push_back({"M2", .009, .036, y, .270});
  }
  p.routing_grids.push_back({"M1", .009, .036, .009, .036});
  p.route.access        = {"M1", "M2", "V1"};
  p.route.branch_layer  = "M3";
  p.route.branch_cut    = "V2";
  p.route.signal_layers = {"M2", "M3", "M4", "M5", "M6", "M7"};
  p.io_pin_layers       = {"M4", "M5"};
  p.tap_master          = "TAPCELL_ASAP7_75t_R";
  p.tap_distance        = 25;
  p.tap_row_halo        = 2;
  p.hold_buffer         = "BUFx2_ASAP7_75t_R";
  // p95 over the 4 x 2 gcells of sha3, liteeth, NVDLA partition_a (2026-11-30): internal 0.156 / 0.043 / 0.139,
  // external 0.294 / 0.077 / 0.245; the middle value of each
  p.gcell_internal_pins = 0.14;
  p.gcell_external_pins = 0.25;
  p.route_layer_adjustment = 0.25;  // flow/platforms/asap7/fastroute.tcl
  auto& pg              = p.pg;
  pg.name               = "pg_asap7";
  pg.reference_revision = "fb65d5b487d2afd443fc1892330f622c776a57ac";
  pg.reference_file     = "flow/platforms/asap7/openRoad/pdn/grid_strategy-M1-M2-M5-M6.tcl";
  pg.followpin_layers   = {"M1", "M2"};
  pg.stripes            = {
      {"M5", .120, .072, 5.4, .300},
      {"M6", .288, .096, 5.4, .513}
  };
  pg.connect     = {{{"M1", "M2"}}, {{"M2", "M5"}}, {{"M5", "M6"}}};
  pg.pin_layer   = "M6";
  // CORE_macro_grid_1 (R0 R180 MX MY) and CORE_macro_grid_2 (R90 R270 MXR90 MYR90): halo 2, no straps.
  pg.macro_grids = {
      {{Orientation::N, Orientation::S, Orientation::FS, Orientation::FN}, 2, {}, {{{"M4", "M5"}}}},
      {{Orientation::W, Orientation::E, Orientation::FE, Orientation::FW}, 2, {}, {{{"M4", "M5"}}}},
  };
  pg.nets      = {"VDD", "VSS"};
  pg.pin_names = {
      {{"VDD", "VDDPE", "VDDCE"}, {"VSS", "VSSE"}}
  };
  return p;
}
// NanGate45 (FreePDK45), following the pinned ORFS platform scripts. The pins are metal1 bars (the LEF calls metal1
// horizontal, the pin shapes are mostly vertical) reached by via1 from metal2, which is vertical: the first routed
// layer crosses the rows, unlike ASAP7 and Sky130HD. Directions, pads and rules come from the LEF.
Tech_profile nangate45() {
  Tech_profile p;
  p.name                = "nangate45";
  p.detect_sites        = {"FreePDK45_38x28_10R_NP_162NW_34O"};
  p.route.access           = {"metal1", "metal2", "via1"};
  p.route.branch_layer     = "metal3";
  p.route.branch_cut       = "via2";
  // ORFS routes metal2 to metal10 (MIN/MAX_ROUTING_LAYER); the detailed router serves at most eight layers, so the
  // stack stops at metal9. metal10 is the second 1.6 um pitch layer, used by ORFS only past metal9.
  p.route.signal_layers    = {"metal2", "metal3", "metal4", "metal5", "metal6", "metal7", "metal8", "metal9"};
  p.io_pin_layers       = {"metal5", "metal6"};  // IO_PLACER_H / IO_PLACER_V
  // flow/platforms/nangate45/fastroute.tcl: 0.5 on metal2-metal3, 0.25 above; the metal4+ value, as one share
  p.route_layer_adjustment = 0.25;
  p.tap_master          = "TAPCELL_X1";
  p.tap_distance        = 120;
  p.tap_row_halo        = 2;
  p.hold_buffer         = "BUF_X1";
  auto& pg              = p.pg;
  pg.name               = "pg_nangate45";
  pg.reference_revision = "fb65d5b487d2afd443fc1892330f622c776a57ac";
  pg.reference_file     = "flow/platforms/nangate45/grid_strategy-M1-M4-M7.tcl";
  pg.followpin_layers   = {"metal1"};
  // pdngen spacing defaults to pitch / nets - width when the script omits it.
  pg.stripes            = {
      {"metal4", .48, 27.52, 56, 2},
      {"metal7", 1.4,  13.6, 30, 2}
  };
  pg.connect     = {{{"metal1", "metal4"}}, {{"metal4", "metal7"}}};
  pg.pin_layer   = "metal7";
  pg.macro_grids = {
      {{Orientation::N, Orientation::S, Orientation::FS, Orientation::FN},
       2, {{"metal5", .93, 4.07, 10, 2}, {"metal6", .93, 4.07, 10, 2}},
       {{{"metal4", "metal5"}}, {{"metal5", "metal6"}}, {{"metal6", "metal7"}}}},
      {{Orientation::W, Orientation::E, Orientation::FE, Orientation::FW},
       2,                              {{"metal6", .93, 19.07, 40, 2}},
       {{{"metal4", "metal6"}}, {{"metal6", "metal7"}}}                        },
  };
  pg.nets      = {"VDD", "VSS"};
  pg.pin_names = {
      {{"VDD", "VDDPE", "VDDCE"}, {"VSS", "VSSE"}}
  };
  return p;
}
Tech_profile sky130hd() {
  Tech_profile p;
  p.name          = "sky130hd";
  p.detect_macros = {"sky130_fd_sc_hd__tapvpwrvgnd_1"};
  p.io_pin_layers = {"met3", "met2"};
  p.tap_master    = "sky130_fd_sc_hd__tapvpwrvgnd_1";
  p.tap_distance  = 14;
  p.hold_buffer   = "sky130_fd_sc_hd__buf_1";
  // p95 over the 4 x 2 gcells of sha3, liteeth, NVDLA partition_a (2026-11-30): internal 0.103 / 0.101 / 0.060,
  // external 0.235 / 0.196 / 0.155; the middle value of each
  p.gcell_internal_pins = 0.10;
  p.gcell_external_pins = 0.20;
  p.route_layer_adjustment = 0.2;  // flow/platforms/sky130hd/fastroute.tcl
  p.legroute_pg_partial_tracks = true;
  // Pins on li1, escape on met1 through mcon, branches on met2. met5 is listed: the detailed router leaves it out (and
  // the global router with it, place.legroute.sync_route_stack) unless route.upper_wide_pads lets the 1.18 um met4
  // pad of the via to met5 claim the next track. The same stack derive_tech_stack read from the LEF without a policy.
  p.route.access        = {"li1", "met1", "mcon"};
  p.route.branch_layer  = "met2";
  p.route.branch_cut    = "via";
  p.route.signal_layers = {"met1", "met2", "met3", "met4", "met5"};
  p.routing_grids = {{"li1", .23, .46, .17, .34}, {"met1", .17, .34, .17, .34}, {"met2", .23, .46, .23, .46},
                     {"met3", .34, .68, .34, .68}, {"met4", .46, .92, .46, .92}, {"met5", 1.7, 3.4, 1.7, 3.4}};
  auto& pg              = p.pg;
  pg.name               = "pg_sky130hd";
  pg.reference_revision = "fb65d5b487d2afd443fc1892330f622c776a57ac";
  pg.reference_file     = "flow/platforms/sky130hd/pdn.tcl";
  pg.followpin_layers   = {"met1"};
  pg.stripes            = {{"met4", 1.60, 11.97, 27.14, 13.57}, {"met5", 1.60, 12, 27.2, 13.6}};
  pg.connect            = {{{"met1", "met4"}}, {{"met4", "met5"}}};
  pg.pin_layer          = "met5";
  pg.macro_grids        = {{{}, 2, {}, {{{"met4", "met5"}}}, true}};
  pg.nets               = {"VDD", "VSS"};
  pg.pin_names          = {{{"VDD", "VDDPE", "VDDCE", "VPWR", "VPB"}, {"VSS", "VSSE", "VGND", "VNB"}}};
  return p;
}
Tech_profile gt2n() {
  Tech_profile p;
  p.name                = "gt2n";
  p.detect_sites        = {"gt2_6t"};
  // HighTide's GT2N flows route on the front side. The LEF lists the backside metals first.
  p.route.access        = {"M1", "M2", "V1"};
  p.route.branch_layer  = "M3";
  p.route.branch_cut    = "V2";
  // Use the lowest eight frontside routing layers, the detailed router's stack limit.
  p.route.signal_layers = {"M2", "M3", "M4", "M5", "M6", "M7", "M8", "M9"};
  p.io_pin_layers       = {"M2", "M3"};
  return p;
}
const std::vector<Tech_profile>& registry() {
  static const std::vector<Tech_profile> profiles{asap7(), nangate45(), sky130hd(), gt2n()};
  return profiles;
}
std::string known_profiles() {
  std::string names;
  for (const auto& p : registry()) {
    names += (names.empty() ? "" : ", ") + p.name;
  }
  return names;
}
}  // namespace
const Pg_macro_grid* Pg_strategy::macro_grid(Orientation orientation) const {
  const Pg_macro_grid* found = nullptr;
  for (const auto& grid : macro_grids) {
    if (grid.orientations.empty()
        || std::find(grid.orientations.begin(), grid.orientations.end(), orientation) != grid.orientations.end()) {
      if (found) {
        // pdngen applies one instance grid per macro: overlapping orientation sets have no defined winner.
        throw std::invalid_argument("power-grid strategy " + name + " has more than one macro grid for an orientation");
      }
      found = &grid;
    }
  }
  return found;
}
bool Tech_profile::provides(Tech_policy need) const {
  switch (need) {
    case Tech_policy::route     : return !route.access.pin.empty();
    case Tech_policy::power_grid: return !pg.name.empty();
  }
  return false;
}
std::span<const Tech_profile> tech_profiles() { return registry(); }
const Tech_profile&           tech_profile(std::string_view name) {
  for (const auto& p : registry()) {
    if (name == p.name || (!p.pg.name.empty() && name == p.pg.name)) {
      return p;
    }
  }
  throw std::invalid_argument("unknown technology profile: " + std::string(name) + " (known: " + known_profiles() + ")");
}
const Tech_profile* detect_tech_profile(const Technology& tech, Tech_policy need) {
  const Tech_profile* found = nullptr;
  for (const auto& p : registry()) {
    if (!p.provides(need)) {
      continue;
    }
    const auto site  = [&](const auto& name) { return tech.sites.contains(name); };
    const auto macro = [&](const auto& name) { return tech.macros.contains(name); };
    if (std::none_of(p.detect_sites.begin(), p.detect_sites.end(), site)
        && std::none_of(p.detect_macros.begin(), p.detect_macros.end(), macro)) {
      continue;
    }
    if (found) {
      throw std::invalid_argument("ambiguous technology profile: LEF matches " + found->name + " and " + p.name);
    }
    found = &p;
  }
  return found;
}
const Tech_profile& resolve_tech_profile(const Technology& tech, std::string_view requested, Tech_policy need) {
  if (requested != "auto") {
    const auto& p = tech_profile(requested);
    if (!p.provides(need)) {
      throw std::invalid_argument("technology profile " + p.name + " has no "
                                  + (need == Tech_policy::route ? "routing policy" : "native power-grid strategy"));
    }
    return p;
  }
  if (const auto* found = detect_tech_profile(tech, need)) {
    return *found;
  }
  throw std::invalid_argument("cannot detect a supported technology profile from the LEF (known: " + known_profiles() + ")");
}
}  // namespace livehd::physical
