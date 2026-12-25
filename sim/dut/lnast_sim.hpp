// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "descriptor.hpp"
#include "hhds/graph.hpp"

// `lhd sim`: lgraph -> typed LNAST (pass.lg2lnast) -> native LLVM state kernels (lnast_llvm). Per DUT it writes the
// kernel objects and `<stem>.dut.json` (the state layout, the kernel schedule and the activity-gating marks); the
// testbench from sim/tb_llvm calls the kernels directly and reads and writes the port words in place.
namespace livehd::lnast_llvm {

struct Sim_request {
  std::vector<std::shared_ptr<hhds::Graph>> graphs;  // the compiled design (never modified: lowered from a private copy)
  std::string top;                                   // full graph name of the DUT root, or empty: see `duts`
  // Names the testbench imports (`import("lg:Top")` -> "Top"). Not empty: only the un-instantiated
  // definitions one of them names are simulated; a library usually also holds definitions nothing
  // instantiates any more (inlined or specialized away), and those need no simulator.
  std::vector<std::string> duts;
  std::string odir;    // the simulator directory (`<workdir>/sim`)
  std::string passes;  // LNAST stream passes (pass.lg2lnast.passes)
  bool dump_bitcode = false;
  bool incremental = true;
  bool unknown_zero = false;                // sim.unknown_zero: `?` bits are 0, else drawn once per run
  std::string dirty = "auto";               // sim.tune.dirty: on | off | auto (activity gating of the kernels)
  std::string region = "auto";              // sim.tune.region: off | on | auto
  std::vector<std::string> observed_cells;  // paths relative to each DUT
  bool prune_dead = false;                  // drop registers no output can see (nothing observes internal state)
  bool random_bypass = false;               // one seeded, checkpointed choice per optional clock group
};

struct Sim_emitted {
  bool ok = false;
  std::string why;             // ok == false: what the flow does not cover (first reason)
  std::vector<sim::Dut> duts;  // native DUT descriptors written (`<stem>.dut.json`)
  size_t words = 0;
  size_t instructions = 0;
  size_t invalid_checks = 0;    // residual invalid-read checks the kernels evaluate
  size_t collision_checks = 0;  // reads of `ordering="none"` memories checked against its writes
  size_t assert_checks = 0;     // assertions of the design
};

Sim_emitted emit_sim(const Sim_request& request);

// The descriptor of the kernels `gen` describes, as `<stem>.dut.json` holds it (sim/formats/dut.md): the
// schedule, every field's state words, the undefined-value sites, and the objects by file name.
// `emit_sim` writes it for each DUT, adding the DUT's `initial` program; `lhd pass lnast-llvm` writes
// it beside the standalone kernels (stem `kernel`), for `lnast_llvm_run`.
struct Result;
sim::Dut describe_kernels(const Result& gen, std::string_view stem, std::string_view module);

}  // namespace livehd::lnast_llvm
