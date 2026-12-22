// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// Audit a LEF bundle: what the reader retained without a rule model, and whether each native consumer (the
// rectangular rule oracle, the signal cut rules, the track router's layer stack, power-grid vias and the cell-edge
// checker) accepts the technology. Usage: lef_coverage tech.lef [cells.lef ...]
#include <algorithm>
#include <exception>
#include <iostream>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "inou/lefdef/cell_edge_rules.hpp"
#include "inou/lefdef/cut_rules.hpp"
#include "inou/lefdef/physical.hpp"
#include "inou/lefdef/routing_rules.hpp"
#include "pass/place/power_grid_vias.hpp"
#include "pass/route/route_tech.hpp"

namespace {
namespace ph = livehd::physical;
std::string join(const auto& items) {
  std::string out;
  for (const auto& item : items) {
    out += (out.empty() ? "" : ", ") + item;
  }
  return out.empty() ? "-" : out;
}
std::string keys(const auto& map) {
  std::vector<std::string> names;
  for (const auto& [name, value] : map) {
    names.push_back(name);
  }
  return join(names);
}
std::string counts(const std::map<std::string, size_t>& map) {
  std::vector<std::string> items;
  for (const auto& [name, count] : map) {
    items.push_back(name + "=" + std::to_string(count));
  }
  return join(items);
}
}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> lefs(argv + 1, argv + argc);
  if (lefs.empty()) {
    std::cerr << "usage: lef_coverage tech.lef [cells.lef ...]\n";
    return 2;
  }
  ph::Technology tech;
  try {
    tech = ph::read_lef(lefs);
  } catch (const std::exception& e) {
    std::cout << "read: ERROR " << e.what() << '\n';
    return 1;
  }
  const auto dbu = tech.dbu;
  std::cout << "read: ok version=" << tech.lef_version << " dbu=" << dbu << " grid=" << tech.manufacturing_grid << " sites=" << tech.sites.size()
            << " macros=" << tech.macros.size() << " vias=" << tech.vias.size() << " viarules=" << tech.via_rules.size()
            << " ndr=" << tech.nondefault_rules.size() << '\n';
  std::cout << "routing layers: " << join(tech.routing_layers) << '\n';
  std::map<std::string, size_t> types;
  for (const auto& [name, type] : tech.layer_types) {
    ++types[type];
  }
  std::cout << "layer types: " << counts(types) << '\n';
  std::cout << "library rules: " << keys(tech.library_rules) << '\n';
  for (const auto& [layer, properties] : tech.other_layer_properties) {
    const auto type = tech.layer_types.find(layer);
    std::cout << "retained " << (type == tech.layer_types.end() ? "(untyped)" : type->second) << ' ' << layer << ": " << keys(properties) << '\n';
  }

  ph::Floorplan fp;
  fp.dbu = dbu;
  // The origin probe represents interior metal. Give boundary rules a
  // rectangular frame without placing the probe on a blocked die edge.
  constexpr double bound = std::numeric_limits<int32_t>::max();
  fp.die = {-bound, -bound, bound, bound};
  int issues = 0;
  try {
    const ph::Signal_metal_rules oracle(tech, fp);
    for (const auto& name : tech.routing_layers) {
      const auto& layer = tech.layers.at(name);
      const auto width = ph::wire_width_dbu(layer, dbu);
      std::string verdict;
      if (!width) {
        verdict = "no even DBU default width";
      } else {
        const bool h = layer.direction == "HORIZONTAL";
        const int64_t w = *width, len = 400 * w;
        const auto check = oracle.rectangle({
            name, h ? ph::Rect{0, 0, double(len),   double(w)}
               : ph::Rect{0, 0,   double(w), double(len)}
        });
        verdict = check.legal ? "ok" : check.reason;
      }
      const bool clear = oracle.clearance(name).has_value();
      // The oracle compiles the retained extensions and fails closed on
      // any remaining unsupported flag, including malformed properties.
      issues += verdict != "ok" || !clear;
      std::cout << "metal " << name << ": oracle=" << verdict << " clearance=" << (clear ? "ok" : "none") << " import-flags=[" << join(layer.rules.unsupported)
                << "] retained-properties=[" << keys(layer.rules.properties) << "] modeled=[" << keys(layer.rules.modeled_properties) << "]\n";
    }
  } catch (const std::exception& e) {
    ++issues;
    std::cout << "metal oracle: ERROR " << e.what() << '\n';
  }
  for (const auto& [name, cut] : tech.cut_layers) {
    std::string verdict;
    try {
      verdict = "ok " + std::to_string(ph::signal_cut_spacing(cut, dbu));
    } catch (const std::exception& e) {
      verdict = std::string("ERROR ") + e.what();
      ++issues;
    }
    std::cout << "cut " << name << ": signal-spacing=" << verdict << " unsupported=[" << join(cut.unsupported) << "] properties=[" << keys(cut.properties)
              << "]\n";
    // Inter-layer cut spacing: what a cut of this layer keeps from the cuts of the layer its rules name (the
    // largest over the cut classes), without and with a parallel run of the two cuts.
    if (ph::has_cut_cross_rules(cut)) {
      try {
        for (const auto& other : ph::cut_cross_layers(cut, dbu)) {
          const auto below = tech.cut_layers.find(other);
          if (below == tech.cut_layers.end()) {
            ++issues;
            std::cout << "cut " << name << ": spacing to " << other << "=ERROR not a cut layer\n";
            continue;
          }
          const auto rule = ph::cut_cross_spacing(cut, other, below->second, dbu);
          const auto show = [](const std::optional<ph::Cut_cross_spacing::Distances>& d) {
            return d ? std::to_string(d->apart) + "/" + std::to_string(d->beside) + (d->centres ? " centres" : "") : std::string("-");
          };
          std::cout << "cut " << name << ": spacing to " << other << " other-nets=" << show(rule.other_nets) << " same-net=" << show(rule.same_net)
                    << (rule.same_net ? (rule.stack ? " stack=yes" : " stack=no") : "") << '\n';
        }
      } catch (const std::exception& e) {
        ++issues;
        std::cout << "cut " << name << ": spacing to another cut layer=ERROR " << e.what() << '\n';
      }
    }
  }
  std::map<std::string, size_t> via_issues, rule_issues;
  for (const auto& [name, via] : tech.vias) {
    for (const auto& feature : via.unsupported) {
      ++via_issues[feature];
    }
  }
  for (const auto& [name, rule] : tech.via_rules) {
    for (const auto& feature : rule.unsupported) {
      ++rule_issues[feature];
    }
  }
  issues += !via_issues.empty() + !rule_issues.empty();
  std::cout << "vias unsupported: " << counts(via_issues) << '\n' << "viarules unsupported: " << counts(rule_issues) << '\n';

  try {
    const auto stack = livehd::routing::derive_tech_stack(tech, dbu, [](const std::string&, bool) { return true; });
    std::vector<std::string> layers, cuts;
    for (const auto& layer : stack.layers) {
      // The wire reach past a via centre and the pad width beside the wire: what the via rules cost a track.
      layers.push_back(layer.name + "(ext=" + std::to_string(layer.ext) + ",bump=" + std::to_string(layer.bump) + ")");
    }
    for (const auto& cut : stack.cuts) {
      // A via that is legal only while no other wire runs beside its cut (LEF58_ENCLOSURE PARALLEL): the router keeps it so.
      cuts.push_back(cut.name + ":" + cut.via + (cut.keeps_neighbours_away() ? "(no wire beside)" : ""));
    }
    std::cout << "track router: ok pins=" << stack.pin_layer << " layers=" << join(layers) << " vias=" << join(cuts) << " unused=" << join(stack.unused)
              << (stack.blocked.empty() ? "" : " (" + stack.blocked + ")") << '\n';
    for (const auto& note : stack.notes) {
      std::cout << "track router note: " << note << '\n';
    }
  } catch (const std::exception& e) {
    ++issues;
    std::cout << "track router: ERROR " << e.what() << '\n';
  }
  for (size_t i = 0; i + 1 < tech.routing_layers.size(); ++i) {
    const auto& lower = tech.routing_layers[i];
    const auto& upper = tech.routing_layers[i + 1];
    try {
      const auto size = [&](const std::string& name) {
        const int64_t w = std::llround(std::max(tech.layers.at(name).width, tech.layers.at(name).pitch_x) * 8 * double(dbu));
        return std::array<int64_t, 2>{w, w};
      };
      const auto via = livehd::placement::make_pg_via(tech, dbu, {lower, upper, size(lower), size(upper)});
      std::cout << "pg via " << lower << '-' << upper << ": ok " << via.rows << 'x' << via.columns << '\n';
    } catch (const std::exception& e) {
      ++issues;
      std::cout << "pg via " << lower << '-' << upper << ": ERROR " << e.what() << '\n';
    }
  }
  try {
    const ph::Cell_edge_rules edges(tech, dbu);
    std::cout << "cell-edge rules: ok\n";
  } catch (const std::exception& e) {
    ++issues;
    std::cout << "cell-edge rules: ERROR " << e.what() << '\n';
  }

  std::map<std::string, size_t> classes, directions, uses, properties, pin_layers, macro_issues;
  for (const auto& [name, macro] : tech.macros) {
    ++classes[macro.klass.empty() ? "(none)" : macro.klass];
    macro_issues["no SIZE"] += !macro.has_size;
    macro_issues["site not in library"] += !macro.site.empty() && !tech.sites.contains(macro.site);
    macro_issues["CORE without SITE"] += macro.klass.starts_with("CORE") && macro.site.empty();
    macro_issues["R90 symmetry"] += macro.symmetry_r90;
    macro_issues["diagonal OBS polygons"] += !macro.obstruction_polygons.empty();
    macro_issues["zero-area OBS"] += !macro.line_obstructions.empty();
    macro_issues["conservative OBS layer"] += !macro.conservative_obstructions.empty();
    for (const auto& property : macro.properties) {
      ++properties[property.name];
    }
    for (const auto& shape : macro.obstructions) {
      macro_issues["OBS on a layer the library does not define"] += !tech.layer_types.contains(shape.layer);
    }
    for (const auto& [pin_name, pin] : macro.pins) {
      ++directions[pin.direction.empty() ? "(none)" : pin.direction];
      ++uses[pin.use.empty() ? "(none)" : pin.use];
      macro_issues["pin without geometry"] += pin.shapes.empty();
      macro_issues["pin with several PORTs"] += pin.port_count() > 1;
      macro_issues["diagonal pin polygons"] += !pin.polygons.empty();
      macro_issues["tristate pin"] += pin.tristate;
      macro_issues["must-join-all-ports"] += pin.must_join_all_ports;
      std::set<std::string> layers;
      for (const auto& shape : pin.shapes) {
        layers.insert(shape.layer);
        macro_issues["pin shape on a layer the library does not define"] += !tech.layer_types.contains(shape.layer);
      }
      if (macro.klass.starts_with("CORE") && pin.use != "POWER" && pin.use != "GROUND") {
        for (const auto& layer : layers) {
          ++pin_layers[layer];
        }
      }
    }
  }
  std::erase_if(macro_issues, [](const auto& item) { return item.second == 0; });
  std::cout << "macro classes: " << counts(classes) << '\n'
            << "pin directions: " << counts(directions) << '\n'
            << "pin uses: " << counts(uses) << '\n'
            << "core signal pin layers: " << counts(pin_layers) << '\n'
            << "macro properties: " << counts(properties) << '\n'
            << "macro notes: " << counts(macro_issues) << '\n'
            << "consumer issues: " << issues << '\n';
  return 0;
}
