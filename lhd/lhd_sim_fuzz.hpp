//  This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// `lhd sim --set sim.fuzz.lambda=NAME` (todo/pyrope/3f-fluid.html subtask I): the randomized harness for any
// `fluid` or `pipe` lambda (or a mod with fluid-style `x`/`x_valid`/`x_retry` ports). lhd writes the testbench
// itself, as ordinary Pyrope `test` code, into `<workdir>/fuzz/fuzz_<NAME>.prp`, and the normal LLVM testbench
// flow (inou/prp/tb_llvm) runs it: random valid on the inputs, random retry on the outputs, and a scoreboard against
// a reference. Two passes: before the compile a stub declares the instances (so their kernels are built), after it
// the full harness is written from the DUT descriptors (`<stem>.dut.json`), which name every port leaf and width.
//
// The reference (sim.fuzz.golden):
//   - empty: a second instance of the same lambda run at another timing (every input presented as soon as it is
//     taken, its outputs held only while the design lags); the two token streams must be equal;
//   - a lambda with fluid outputs: the same scheme with that lambda as the second instance;
//   - a `comb` lambda (no handshake): output token j of every output must equal the comb of input token j of
//     every input (each firing takes one token from every input and gives one to every output);
//   - a `pipe[N]` lambda under test (no handshake ports) needs a comb golden: output at cycle t == golden(input t-N).
// Token payloads are a hash of (lhd.seed, port, leaf, token index), so a run is reproducible and a lost, duplicated
// or reordered token shows up as a payload mismatch, reported once with the output, token index and cycle.

#include <cstdint>
#include <string>
#include <vector>

#include "lhd.hpp"

namespace lhd::sim_fuzz {

struct Config {
  std::string lambda;          // sim.fuzz.lambda: the lambda under test (empty: no harness)
  std::string golden;          // sim.fuzz.golden: the reference lambda (empty: the lambda itself)
  uint32_t    tokens = 200;    // sim.fuzz.tokens: tokens per input
  uint32_t    valid  = 50;     // sim.fuzz.valid: % chance an idle input presents its next token in a cycle
  uint32_t    retry  = 30;     // sim.fuzz.retry: % chance an output is retried in a cycle
  uint32_t    jitter = 0;      // sim.fluid.jitter: % chance a fluid flop holds its token in a cycle
  uint64_t    seed   = 0;      // lhd.seed (--seed)
};

// Reads sim.fuzz.* / sim.fluid.jitter and lhd.seed; throws Lhd_error{usage} on an out-of-range value.
Config parse(const Options& opts);

// The generated testbench of `cfg` under the sim root.
std::string harness_path(const std::string& simroot, const Config& cfg);

// Before the compile: a stub that declares the instances, so the DUT and the golden get kernels.
void write_stub(const std::string& path, const Config& cfg);

// After the compile: the full harness from the descriptors in `simdir`. `sources` are searched for a
// `pipe[N] <lambda>` declaration when the lambda has no handshake ports. Throws Lhd_error.
void write_harness(const std::string& path, const std::string& simdir, const Config& cfg,
                   const std::vector<std::string>& sources);

}  // namespace lhd::sim_fuzz
