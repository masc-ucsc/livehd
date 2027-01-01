// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// Extract the wires of an existing routed DEF, without placement, routing or timing repair.
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "inou/lefdef/physical.hpp"
#include "pass/place/rcx.hpp"

namespace ph = livehd::physical;

int main(int argc, char** argv) try {
  const bool disable_coupling = argc > 1 && std::string_view(argv[1]) == "--debug-disable-coupling-capacitance";
  if (disable_coupling) {
    ++argv;
    --argc;
  }
  if (argc < 7) {
    std::cerr << "usage: rcx_def [--debug-disable-coupling-capacitance] design.def output.spef cells.lib setRC.tcl rcx.rules tech.lef [cells.lef ...]\n";
    return 2;
  }
  const auto tech = ph::read_lef(std::vector<std::string>(argv + 6, argv + argc));
  const auto fp = ph::read_def_snapshot(argv[1], &tech);
  auto model = livehd::placement::technology_route_rc(tech, argv[3], argv[4]);
  std::ifstream deck(argv[5]);
  if (!deck) {
    throw std::runtime_error("unreadable RCX rules");
  }
  const auto rules = livehd::rcx::Rules::read(deck, tech, &model);

  std::map<std::string, bool> inputs;
  for (const auto& port : fp.terminals) {
    inputs.emplace(port.name, port.direction == "INPUT");
  }
  std::map<livehd::Name, const ph::Macro*> masters;
  for (const auto& inst : fp.components) {
    masters.emplace(inst.name, &tech.macros.at(inst.macro.str()));
  }
  // The normal extraction API matches the design by driver. Provide only
  // identities, never estimated wires, so missing geometry stays observable.
  ph::Parasitics drivers;
  size_t candidates = 0;
  size_t ambiguous = 0;
  size_t bare = 0;
  for (const auto& net : fp.nets) {
    if (net.connections.size() < 2 || net.use == "POWER" || net.use == "GROUND") {
      continue;
    }
    ++candidates;
    if (net.wires.empty()) {
      ++bare;
      continue;
    }
    ph::Rc_net driver;
    unsigned sources = 0;
    for (const auto& p : net.connections) {
      const bool source = p.instance == "PIN" ? inputs.at(p.pin.str())
                                              : masters.at(p.instance)->pins.at(p.pin.str()).direction == "OUTPUT";
      if (source) {
        ++sources;
        driver.driver = livehd::Pin_label(p.instance, p.pin);
      }
    }
    if (sources != 1) {
      ++ambiguous;
      continue;
    }
    drivers.nets.push_back(std::move(driver));
  }
  auto rc = livehd::rcx::detailed_route(fp, tech, drivers, std::move(model), {}, &rules, 2);
  if (disable_coupling) {
    rc.drop_coupling();
  }
  // No parasitic model is fabricated for a net that failed extraction.
  // Renumber the two incident indices of each mutual capacitor after compaction.
  size_t kept = 0;
  std::vector<size_t> index(rc.nets.size(), rc.nets.size());
  for (size_t i = 0; i < rc.nets.size(); ++i) {
    if (rc.nets[i].tree.nodes.empty()) {
      continue;
    }
    index[i] = kept;
    if (kept != i) {
      rc.nets[kept] = std::move(rc.nets[i]);
    }
    ++kept;
  }
  rc.nets.resize(kept);
  for (auto& pair : rc.pairs) {
    for (auto& n : pair.net) {
      if (index.at(n) >= kept) {
        throw std::logic_error("coupling on an unextracted net");
      }
      n = index.at(n);
    }
  }
  for (size_t i = 0; i < rc.failed.size() && i < 4; ++i) {
    std::cerr << rc.failed[i].first << " " << rc.failed[i].second << '\n';
  }
  std::cout << "{\"nets\":" << candidates << ",\"extracted\":" << kept << ",\"coupled_pairs\":" << rc.pairs.size()
            << ",\"unwired\":" << bare << ",\"ambiguous\":" << ambiguous << ",\"failed\":" << rc.failed.size() << "}\n";
  if (!kept) {
    return 1;
  }
  std::ofstream out(argv[2]);
  livehd::rcx::write_spef(out, fp.design, rc);
  out.close();
  return out ? 0 : 1;
} catch (const std::exception& e) {
  std::cerr << "rcx_def: " << e.what() << '\n';
  return 1;
}
