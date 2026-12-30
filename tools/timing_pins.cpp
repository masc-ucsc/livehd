// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// What the timer of the flow computes for every pin of a placed design with the wires of a SPEF, for a comparison pin by pin with
// another timer that reads the same files. One line per item with tabs between the values, times in ps and loads in fF:
//   W  setup WNS  setup TNS  hold WNS  hold TNS
//   P  cell  pin  clock|data  {late arrival, late slew, early arrival, early slew} of the rise and of the fall  Elmore delay from the
//      driver  net number (-1: none)  1 for a driver  cell type  total load of the net
//   E  cell  pin  setup slack  hold slack
// The cell of a port is empty. The clocks are propagated.
#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "attrs.hpp"
#include "clock_spef.hpp"
#include "core/file_utils.hpp"
#include "inou/lefdef/mapped_graph.hpp"
#include "pass/timing/physical_rank.hpp"

namespace fast = livehd::timing::fast;
namespace ph = livehd::physical;

namespace {
std::string read(const std::string& path) {
  auto data = livehd::file_utils::read_file(path);
  if (!data) {
    throw std::runtime_error("cannot read " + path);
  }
  return std::move(*data);
}

// True for the second of the two values of an option.
bool second(std::string_view option, std::string_view value, std::string_view first, std::string_view other) {
  if (value != first && value != other) {
    throw std::invalid_argument(std::format("{} expects {} or {}", option, first, other));
  }
  return value == other;
}

void print(const fast::Physical_ranker& ranker) {
  const auto& engine = *ranker.engine();
  const auto& bound = *ranker.bound();
  const auto& netlist = *bound.netlist;
  std::vector<std::string_view> port(netlist.cells());
  for (const auto& p : netlist.ports()) {
    port[p.cell] = p.name;
  }
  const auto label = [&](uint32_t pin) {
    const auto cell = netlist.cell_of(pin);
    return bound.cell_node[cell].is_invalid() ? std::format("\t{}", port[cell]) : std::format("{}\t{}", bound.name(cell), netlist.pin_type(pin).name);
  };
  float hold_wns = 0, hold_tns = 0;
  for (const auto& clock : engine.report().clocks) {
    hold_wns = std::min(hold_wns, clock.hold_wns_ps);
    hold_tns += clock.hold_tns_ps;
  }
  std::cout << std::format("W\t{}\t{}\t{}\t{}\n", engine.report().wns_ps, engine.report().tns_ps, hold_wns, hold_tns);
  for (uint32_t pin = 0; pin < netlist.pins(); ++pin) {
    const bool clock = engine.clock_network(pin);
    std::cout << std::format("P\t{}\t{}", label(pin), clock ? "clock" : "data");
    for (unsigned t = 0; t < 2; ++t) {
      if (clock) {
        const auto late = engine.clock_edge(pin, 0, t, false), early = engine.clock_edge(pin, 0, t, true);
        std::cout << std::format("\t{}\t{}\t{}\t{}", late.arrival, late.slew, early.arrival, early.slew);
      } else {
        std::cout << std::format("\t{}\t{}\t{}\t{}", engine.arrival(pin, 0, t), engine.slew(pin, 0, t), engine.early_arrival(pin, t),
                                 engine.early_slew(pin, t));
      }
    }
    const auto net = netlist.net_of(pin);
    const bool none = net == fast::no_index;
    std::cout << std::format("\t{}\t{}\t{:d}\t{}\t{}\n", engine.wire_delay(pin, 0), none ? -1 : static_cast<int64_t>(net), netlist.is_driver(pin),
                             netlist.types().type(netlist.type_of(netlist.cell_of(pin))).name, none ? 0.f : engine.net_load_ff(net, 0));
  }
  for (const auto pin : engine.endpoint_pins()) {
    std::cout << std::format("E\t{}\t{}\t{}\n", label(pin), engine.endpoint_setup_slack(pin), engine.hold_slack(pin));
  }
  for (const auto& list : {ranker.unsupported(), engine.report().unsupported}) {
    for (const auto& what : list) {
      std::cerr << "unsupported " << what << '\n';
    }
  }
}
}  // namespace

int main(int argc, char** argv) {
  try {
    std::string def, sdc, spef, liberty;
    std::vector<std::string> lefs;
    fast::Physical_ranker::Options options;
    for (int i = 1; i < argc; i += 2) {
      const std::string_view option = argv[i];
      if (i + 1 == argc) {
        throw std::invalid_argument("missing argument for " + std::string(option));
      }
      const std::string value = argv[i + 1];
      if (option == "--def") {
        def = value;
      } else if (option == "--lef") {
        lefs.push_back(value);
      } else if (option == "--liberty") {
        liberty += read(value) + "\n";
      } else if (option == "--sdc") {
        sdc = value;
      } else if (option == "--spef") {
        spef = value;
      } else if (option == "--driver-load") {
        options.model.effective_load = second(option, value, "total", "effective");
      } else if (option == "--default-arcs") {
        options.model.default_arcs = second(option, value, "false", "true");
      } else if (option == "--clock-credit") {
        options.model.opposite_credit = second(option, value, "same_edge", "same_pin");
      } else if (option == "--io-load-ff") {
        const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), options.output_load_ff);
        if (error != std::errc{} || end != value.data() + value.size() || !std::isfinite(options.output_load_ff) || options.output_load_ff < 0) {
          throw std::invalid_argument("--io-load-ff expects a finite nonnegative pin load");
        }
      } else {
        throw std::invalid_argument("unknown option " + std::string(option));
      }
    }
    if (def.empty() || lefs.empty() || liberty.empty() || sdc.empty() || spef.empty()) {
      throw std::invalid_argument(
          "usage: timing_pins --def FILE --lef FILE... --liberty FILE... --sdc FILE --spef FILE [--driver-load total|effective] "
          "[--default-arcs false|true] [--clock-credit same_edge|same_pin] [--io-load-ff FF]");
    }
    const auto tech = ph::read_lef(lefs);
    auto fp = ph::read_def_snapshot(def, &tech);
    // Cells with supply pins only are in no Liberty.
    std::erase_if(fp.components, [&](const auto& cell) {
      const auto& m = tech.macros.at(cell.macro);
      return (m.klass == "CORE SPACER" || m.klass == "CORE WELLTAP" || m.klass.starts_with("ENDCAP"))
             && std::ranges::all_of(m.pins, [](const auto& p) { return p.second.use == "POWER" || p.second.use == "GROUND"; });
    });
    hhds::GraphLibrary library;
    const auto graph = ph::mapped_graph(library, fp, tech, nullptr, false);
    const auto wires = std::make_shared<ph::Parasitics>(ph::clock_report_spef(spef, fp, tech));
    options.liberty_texts.push_back(std::move(liberty));
    options.sdc_text = read(sdc);
    options.default_constraints = true;
    options.propagate_clocks = true;
    fast::Physical_ranker ranker(std::move(options));
    (void)ranker.evaluate(graph, wires, wires->timing_cuts);
    print(ranker);
    return std::cout.good() ? 0 : 1;
  } catch (const std::exception& error) {
    std::cerr << "timing_pins: " << error.what() << '\n';
    return 1;
  }
}
