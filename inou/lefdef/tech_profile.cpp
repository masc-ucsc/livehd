// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "tech_profile.hpp"

#include <algorithm>
#include <set>
#include <sstream>
#include <stdexcept>

namespace livehd::physical {
const Pg_macro_grid* Pg_strategy::macro_grid(Orientation orientation) const {
  const Pg_macro_grid* found = nullptr;
  for (const auto& grid : macro_grids) {
    if (grid.orientations.empty() || std::find(grid.orientations.begin(), grid.orientations.end(), orientation) != grid.orientations.end()) {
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
std::shared_ptr<const Tech_profile> parse_tech_policy(std::string_view text) {
  auto policy = std::make_shared<Tech_profile>();
  auto& p = *policy;
  auto& pg = p.pg;
  std::set<std::string> seen;
  auto invalid = [](const std::string& key) { return std::invalid_argument("invalid LEF LHD_POLICY " + key); };
  while (!text.empty()) {
    const auto end = text.find(';');
    std::istringstream row{std::string(text.substr(0, end))};
    text = end == text.npos ? std::string_view{} : text.substr(end + 1);
    std::string key;
    if (!(row >> key)) {
      continue;
    }
    if (!seen.insert(key).second && key != "TRACK" && key != "STRIPE" && key != "CONNECT" && key != "MACRO" && key != "MACRO_STRIPE"
        && key != "MACRO_CONNECT") {
      throw invalid("duplicate " + key);
    }
    auto token = [&]() {
      std::string word;
      if (!(row >> word)) {
        throw invalid(key);
      }
      return word;
    };
    auto number = [&](bool positive = false) {
      double v = 0;
      if (!(row >> v) || !std::isfinite(v) || v < 0 || (positive && v == 0)) {
        throw invalid(key);
      }
      return v;
    };
    auto list = [&]() {
      std::vector<std::string> words{token()};
      for (std::string word; row >> word;) {
        words.push_back(word);
      }
      return words;
    };
    if (key == "NAME") {
      p.name = token();
    } else if (key == "ROUTE") {
      auto& r = p.route;
      r.access = {token(), token(), token()};
      r.branch_layer = token();
      r.branch_cut = token();
      r.signal_layers = list();
      if (r.signal_layers.size() < 2 || r.signal_layers[0] != r.access.escape || r.signal_layers[1] != r.branch_layer || r.allows(r.access.pin)
          || std::set<std::string>(r.signal_layers.begin(), r.signal_layers.end()).size() != r.signal_layers.size()) {
        throw invalid(key);
      }
    } else if (key == "IO") {
      p.io_pin_layers = {token(), token()};
      if (p.io_pin_layers[0] == p.io_pin_layers[1]) {
        throw invalid(key);
      }
    } else if (key == "TRACK") {
      p.routing_grids.push_back({token(), number(), number(true), number(), number(true)});
    } else if (key == "TAP") {
      p.tap_master = token();
      p.tap_distance = number(true);
      p.tap_row_halo = number();
    } else if (key == "HOLD_BUFFER") {
      p.hold_buffer = token();
    } else if (key == "CAPACITY") {
      p.gcell_internal_pins = number();
      p.gcell_external_pins = number();
      p.route_layer_adjustment = number();
      if (p.route_layer_adjustment >= 1) {
        throw invalid(key);
      }
    } else if (key == "PARTIAL_TRACKS") {
      p.legroute_pg_partial_tracks = true;
    } else if (key == "GRID") {
      pg.name = token();
      pg.pin_layer = token();
      pg.nets = {token(), token()};
      pg.followpin_layers = list();
    } else if (key == "REFERENCE") {
      pg.reference_file = token();
      pg.reference_revision = token();
    } else if (key == "POWER" || key == "GROUND") {
      pg.pin_names[key == "GROUND"] = list();
    } else if (key == "MACRO") {
      auto& grid = pg.macro_grids.emplace_back();
      grid.halo = number();
      for (const auto& o : list()) {
        if (o == "OVER_BOUNDARY") {
          grid.over_boundary = true;
        } else if (o != "ALL") {
          grid.orientations.push_back(parse_orientation(o));
        }
      }
    } else if (key == "STRIPE" || key == "MACRO_STRIPE") {
      if (key == "MACRO_STRIPE" && pg.macro_grids.empty()) {
        throw invalid(key);
      }
      auto& stripes = key == "STRIPE" ? pg.stripes : pg.macro_grids.back().stripes;
      stripes.push_back({token(), number(true), number(), number(true), number()});
    } else if (key == "CONNECT" || key == "MACRO_CONNECT") {
      if (key == "MACRO_CONNECT" && pg.macro_grids.empty()) {
        throw invalid(key);
      }
      auto& links = key == "CONNECT" ? pg.connect : pg.macro_grids.back().connect;
      links.push_back({token(), token()});
      if (links.back()[0] == links.back()[1]) {
        throw invalid(key);
      }
    } else {
      throw invalid(key);
    }
    if (std::string extra; row >> extra) {
      throw invalid(key + " unexpected " + extra);
    }
  }
  if (p.name.empty() || p.name == "auto" || !seen.contains("IO") || (!seen.contains("ROUTE") && !seen.contains("GRID"))) {
    throw invalid("requires NAME, IO and ROUTE or GRID");
  }
  if (seen.contains("GRID")) {
    if (pg.nets[0] == pg.nets[1] || pg.pin_names[0].empty() || pg.pin_names[1].empty() || p.tap_master.empty()) {
      throw invalid("GRID requires distinct supply nets, POWER, GROUND and TAP");
    }
    for (unsigned i = 0; i < 8; ++i) {
      pg.macro_grid(static_cast<Orientation>(i));  // Reject ambiguous orientation matches at import.
    }
  } else if (!pg.stripes.empty() || !pg.connect.empty() || !pg.macro_grids.empty() || seen.contains("POWER") || seen.contains("GROUND")) {
    throw invalid("missing GRID");
  }
  return policy;
}
const Tech_profile* detect_tech_profile(const Technology& tech, Tech_policy need) {
  return tech.policy && tech.policy->provides(need) ? tech.policy.get() : nullptr;
}
const Tech_profile& resolve_tech_profile(const Technology& tech, std::string_view requested, Tech_policy need) {
  const auto* p = detect_tech_profile(tech, need);
  if (!p || (requested != "auto" && requested != p->name && (p->pg.name.empty() || requested != p->pg.name))) {
    throw std::invalid_argument("no matching " + std::string(need == Tech_policy::route ? "routing" : "power-grid") + " policy for " + std::string(requested)
                                + " in the supplied LEFs (LIBRARY LHD_POLICY)");
  }
  return *p;
}
}  // namespace livehd::physical
