// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// Fixed topology with many equally late sinks. Rebuild the same starting
// graph for every method and compare the published result with a fresh STA.
#include <chrono>
#include <cmath>
#include <format>
#include <print>
#include <stdexcept>
#include <string_view>
#include <vector>

#include "cell_netlist.hpp"
#include "hhds/attrs/name.hpp"
#include "node_util.hpp"
#include "pass/timing/critical_targets.hpp"
#include "pass/tmap/design_sizer.hpp"
#include "pass/tmap/test_library.hpp"

namespace {
using namespace livehd;
void measure(const tmap::Match_library& cells, const timing::fast::Report_inputs& inputs, unsigned width, unsigned stages, int k, bool mesh) {
  hhds::GraphLibrary library;
  auto top = library.create_io("top");
  constexpr unsigned lanes = 32;
  const unsigned ports = mesh ? width : width / lanes;
  for (unsigned i = 0; i < ports; ++i) {
    top->add_input(std::format("a{}", i), i + 1);
  }
  for (unsigned i = 0; i < width; ++i) {
    top->add_output(std::format("y{}", i), i + ports + 1);
  }
  auto graph = top->create_graph();
  unsigned gate = 0;
  while (gate < cells.size() && cells.gate(gate).name != (mesh ? "NAND2x1" : "INVx1")) {
    ++gate;
  }
  if (gate == cells.size()) {
    throw std::runtime_error("missing gate in the synthetic library");
  }
  const auto master = synth::declare_cell(library, cells.cells().type(gate)).io;
  std::vector<decltype(graph->get_input_pin("a0"))> previous;
  for (unsigned i = 0; i < width; ++i) {
    previous.push_back(graph->get_input_pin(std::format("a{}", mesh ? i : i / lanes)));
  }
  auto outputs = previous;
  for (unsigned j = 0; j < stages; ++j) {
    for (unsigned i = 0; i < width; ++i) {
      auto cell = graph_util::create_typed_node(*graph, Ntype_op::Sub);
      cell.set_subnode(master);
      cell.attr(hhds::attrs::name).set(std::format("u{}_{}", i, j));
      if (mesh) {
        // One control per word every fourth level. The other levels
        // reconverge at progressively larger distances between lanes.
        const auto side = j % 4 == 0 ? (i / lanes) * lanes + (j / 4) % lanes : (i + (1u << (j % 12))) % width;
        previous[side].connect_sink(cell.create_sink_pin("A"));
      }
      previous[i].connect_sink(cell.create_sink_pin(mesh ? "B" : "A"));
      outputs[i] = cell.create_driver_pin("Y");
    }
    previous.swap(outputs);
  }
  for (unsigned i = 0; i < width; ++i) {
    previous[i].connect_sink(graph->get_output_pin(std::format("y{}", i)));
  }
  tmap::Design_size_options options;
  if (mesh) {
    options.max_fanout = 8;
    options.work = tmap::Timing_budget::bsyn();
  } else {
    options.area_sweeps = 0;
  }
  options.candidate = k == -2 ? tmap::Candidate_sizing::automatic : tmap::Candidate_sizing::full;
  options.local_logic = k >= 0;
  options.frozen_sweeps = k > 0 ? k : 0;
  const auto start = std::chrono::steady_clock::now();
  const auto s = tmap::size_design(library, "top", inputs, cells, options);
  const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
  timing::fast::Synth_timing fresh(*graph, inputs);
  auto& timer = fresh.engine();
  const auto& f = s.frozen;
  if (!timer.virtual_buffer_count() || std::abs(s.wns_after_ps - timer.wns()) > .001 || std::abs(s.tns_after_ps - timer.tns()) > .001) {
    throw std::runtime_error("the published graph disagrees with the sizing timer or lost its virtual loads");
  }
  const auto& report = timer.report();
  std::println("{},{:.2f},{},{},{},{},{},{},{},{},{:.2f},{:.2f},{:.3f},{:.3f},{:.2f},{:.2f},{:.2f},{},{},{},{}",
               k == -2  ? (s.batch_candidate     ? "auto-batch"
                           : s.bounded_candidate ? "auto-path"
                                                 : "auto-full")
               : k < 0  ? "broad"
               : k == 0 ? "local"
                        : std::format("frozen{}", k),
               ms, s.trials, f.visits, f.moves, f.reversals, f.epochs, f.rejected, f.screened, f.evaluations, f.sta_ms, f.incremental_ms, s.wns_before_ps,
               s.wns_after_ps, s.tns_before_ps, s.tns_after_ps, s.area_after + timer.virtual_buffer_area(),
               report.slew_violations + report.capacitance_violations + report.fanout_violations, s.timing_work, s.work_limited, timer.virtual_buffer_count());
}
}  // namespace

int main(int argc, char** argv) {
  const bool mesh = argc == 4 && std::string_view(argv[3]) == "mesh";
  if (argc != 1 && argc != 3 && !mesh) {
    std::println("usage: frozen_sizer_bench [lanes stages [mesh]]");
    return 1;
  }
  const unsigned width = argc >= 3 ? std::stoul(argv[1]) : 1024;
  const unsigned stages = argc >= 3 ? std::stoul(argv[2]) : 4;
  if (!width || width % 32 || width > 16384 || !stages || stages > 64) {
    std::println("Use 32 to 16384 lanes in multiples of 32 and 1 to 64 stages");
    return 1;
  }
  livehd::timing::fast::Report_inputs inputs;
  inputs.liberty_text = livehd::tmap::test::sized_library();
  inputs.sdc_text = "create_clock -name v -period 300\n";
  inputs.io_load_ff = 100;
  inputs.time_unit_ps = 1;
  inputs.critical_targets = livehd::timing::fast::Critical_target_policy{10, 100};
  inputs.virtual_input_buffer = "BUFx1";
  inputs.virtual_input_fanout = 8;
  if (mesh) {
    inputs.critical_targets->max_cell_percent = 10;
    inputs.virtual_data_limits = [](const auto& bound, const auto&) {
      return livehd::timing::fast::Report_inputs::Data_limits{.caps = std::vector<uint32_t>(bound.netlist->nets(), 8)};
    };
  }
  const auto cells = livehd::tmap::test::timed_library_of(inputs.liberty_text);
  std::println(
      "mode,ms,trials,visits,moves,reversals,epochs,rejected,screened,full,full_ms,incremental_ms,wns0,wns,tns0,tns,area,violations,work,limited,buffers");
  for (int k : {-1, 0, 1, 2, 4, -2}) {
    measure(cells, inputs, width, stages, k, mesh);
  }
}
