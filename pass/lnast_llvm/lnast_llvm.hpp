//  This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

class Lnast;

// Generate native LLVM state kernels straight from the typed LNAST pass.lg2lnast emits (every
// statement result carries a type_spec from the proven range), without going through the lgraph
// cgen/color pipeline (pass/lg2lnast/README.md).
namespace livehd::lnast_llvm {

struct Field {
  std::string name;
  uint32_t    bits   = 0;
  bool        sign   = false;  // signed carrier (min < 0)
  size_t      word   = 0;      // first state word (little endian, whole words)
  uint64_t    init   = 0;      // registers: power-on value (low word)
  // Registers only. `has_init`: the register declares an initial/reset value (`init_words`, two's
  // complement over `bits`, little endian). `entries` > 0: a memory of that many entries of
  // `entry_bits` bits each, stored in the natural layout (Cgen_llvm::array_state_words); `bits` is
  // then the whole footprint.
  bool                  has_init = false;
  // Power-on value of state without an initializer (lnast_sim_rt.hpp, `fill`): 0 zero, 1 unknown or
  // zero under sim.init_zero, 2 unknown.
  uint8_t               fill     = 0;
  std::vector<uint64_t> init_words;
  // A memory preloaded from a file (`std.readmemh/b`): the runtime reads it at power-on (radix 16 or 2).
  std::string           image_path;
  int                   image_radix = 0;
  uint64_t              entries    = 0;
  uint32_t              entry_bits = 0;
  // Inputs only, with activity gating: the kernels (their dirty bits) that read this input.
  std::vector<uint32_t> marks;
};

// The generated simulator: a list of state kernels `void k(uint64_t* state, void**)` over one flat
// state allocation of `words` 64-bit words. One clock period is: write the inputs, call every
// `edge_functions` kernel in order (clock low: the next state, memory writes), then `commit_function`
// (when not empty: the rising edge -- registers take their next value, or their reset value), then
// the `fall_functions` kernels and `fall_commit_function` (clock high, then the falling edge: present
// only for a design with negedge registers or latches open while the clock is high), then every
// `settle_functions` kernel in order (clock low again: the outputs, on the new state). The settle
// kernels alone settle the outputs on the current state without an edge (power-on, a loaded
// checkpoint).
//
// Activity gating (`gate_bits` > 0): kernel number g -- counting through `edge_functions`, then
// `fall_functions`, then `settle_functions` -- owns bit g of the `gate_bits` dirty bits that start at
// state word `gate_word`. The caller runs a kernel only when its bit is set and clears the bit BEFORE
// the call (a kernel may set its own again); the commit kernels always run. The kernels set the bits
// themselves when they change what another kernel reads. The caller sets every bit after it wrote
// state on its own (power-on, a loaded checkpoint), and the bits in an input's `marks` whenever it
// stores a different value into that input.
struct Result {
  bool                      ok = false;
  std::string               why;  // first unsupported construct (ok == false)
  std::vector<std::string>  edge_functions, fall_functions, settle_functions;
  std::string               commit_function, fall_commit_function;
  std::vector<std::string>  objects;  // every native object written
  std::vector<Field>        inputs, outputs, regs;
  std::vector<std::string>  clocks;  // top inputs that are clocks (no state word)
  size_t                    words = 0;
  size_t                    gate_word = 0, gate_bits = 0;
  size_t                    instructions = 0;
  // 3f-fluid TG (token regions, Sim_objects::region): empty, or one entry per `edge_functions` kernel.
  // An entry with `word` >= 0 is a region kernel: the caller runs it exactly when bits [shift, shift +
  // width) of state word `word` are not all zero (all zero when `neg`), read right before the call,
  // and never by its dirty bit (it is nobody's reader: its bit, when gated, is ignored and left out of
  // any group test). Skipping it is exact: while that predicate is off its registers hold, and nothing
  // outside its kernels reads what they compute.
  struct Guard {
    int64_t  word  = -1;
    uint32_t shift = 0, width = 0;
    bool     neg   = false;
  };
  std::vector<Guard> edge_guards;
  // sim.warn_undefined (Sim_objects::warn_undefined): a statement that can compute a value the source
  // leaves undefined (a division or remainder by zero, a memory access outside its array) owns one
  // state word, set non-zero by the edge kernels when it happens. The words are consecutive, in this
  // order; the caller reports a site and clears its word.
  struct Undefined {
    std::string what;   // e.g. "division by zero"
    std::string where;  // "file:line", else module.value
    size_t      word = 0;
    // 3f-fluid C (decision Q4): an invalid-read check ("invalid read (…)", a
    // commit point tolg could not prove valid) is a simulation ERROR.
    bool        fatal = false;
  };
  std::vector<Undefined> undefined;
  // Summary flag word set non-zero whenever any undefined site triggers; -1 when `undefined` is empty.
  int64_t                undefined_any_word = -1;
};

// Writes `<dir>/kernel*.llvm.o` and `<dir>/kernel.json` (the layout and the kernel lists, for
// lnast_llvm_run). `lib` holds every lowered module (instances are inlined).
Result generate(const Lnast& ln, const std::vector<std::shared_ptr<Lnast>>& lib, const std::string& dir);

// The `lhd sim` form. `object` is the path stem of the objects: `<stem minus .llvm.o>-e<N>.llvm.o`
// (edge), `-c.llvm.o` (commit) and `-s<N>.llvm.o` (settle); kernels are named `<symbol>_e<N>` and so
// on. `json`: optional layout file.
struct Sim_objects {
  std::string symbol;
  std::string object;
  std::string json;
  // true: every `?` bit of a literal is 0 (sim.unknown_zero). false (the `lhd sim` default): each `?`
  // literal is drawn ONCE per run from the seeded PRNG, so an unspecified bit cannot be relied on.
  bool        incremental    = true;
  bool        unknown_zero   = true;
  // true: instrument the undefined accesses sim.warn_undefined reports (Result::undefined).
  bool        warn_undefined = false;
  bool        dump_bitcode   = false;
  // sim.tune.dirty: "on" gates the kernels by activity, "off" never does, "auto" decides from the size of the design
  // (see Gen::run).
  std::string dirty          = "auto";
  // 3f-fluid TG2: sim.tune.region, token-region kernels (Result::edge_guards): "off" none, "on" every region of the
  // minimum size, "auto" the regions a static cost model expects to pay (and, on a design too large for activity
  // gating, gating with them when they cover a large share of it). LHD_SIM_LNAST_REGION (debug) overrides it.
  std::string region         = "auto";  // owner ruling R-D: the same default as sim.tune.region (lhd.hpp)
  // Drop the registers that cannot influence any output or memory (the cones that feed only them go too). Their fields
  // stay in the catalog but are never updated, so it is only for runs that observe outputs (no VCD, probe or query).
  bool        prune_dead     = false;
  std::vector<std::string> observed_cells;
  // 3f-fluid VP: the top's hidden `<entry>__valid` inputs (graph attr
  // valid_port_inputs): the testbench drives valid values, so they read 1.
  std::vector<std::string> valid_tie_inputs;
};
Result generate_sim(const Lnast& ln, const std::vector<std::shared_ptr<Lnast>>& lib, const Sim_objects& out);

}  // namespace livehd::lnast_llvm
