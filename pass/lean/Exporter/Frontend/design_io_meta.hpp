// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "certificate_ir.hpp"
#include "design_scan.hpp"

namespace lean_export {

// The IO/clock SIDECAR: what a runtime needs to drive a certificate that the
// certificate itself does not say.
//
// A `DesignCert` names its inputs by ORDINAL and nothing else. A caller holding
// an RTL port list has no way to build the input array from it -- which port is
// ordinal 3, how wide it is, whether the model reads it at all, and how long the
// array must be. That mapping is this file.
//
// It is derived from the SAME owned scan and certificate IR the emitter formats,
// never from the graph: a sidecar reconstructed from HHDS could disagree with
// the certificate it is supposed to describe, and the disagreement would only
// show at runtime.
//
// THE FILE, `<top>_io.json` (`io_meta_json`), `schema_version` 2, `kind`
// "lean_design_io": `top`, `runtime_input_arity`, then `inputs`, `outputs`,
// `clocks`, `flops` and `memories`, each entry with the keys of the structs
// below in their order. Readers: `IoMeta.load` (pass/lean/tools/HDLProof/Run/
// IoMeta.lean), `lhd_ckpt import-lhd`, scripts/check_io_sidecar.py.
//
// `sim` (schema 2): every flop and memory, as the last key of its entry, gives
// the name `lhd sim` gives that element: the `name` of its field in
// `<stem>.dut.json` (kind 2 a flop, 3 a memory; sim/formats/dut.md), which
// `lhd sim --list-signals` prints after the testbench's instance. It is computed
// by the functions lhd sim's lowering names them with (graph/sim_names.hpp), on
// the graph this certificate was exported from. A flatten (compile.flatten, a
// Yosys reader) names an instance's state `<instance>.<name>`, as lhd sim does
// for an instance it keeps, so it is also lhd sim's name for a hierarchy whose
// instances have names without `\` or a backquote. JSON null when the graph
// cannot give it: the element has no name (lhd sim numbers it `__reg<n>` /
// `__mem<n>`, counters of its own lowering), or two flops, or two memories,
// would get the same one. It is never guessed. A port has no `sim`: its `name`
// is lhd sim's too (both are the top's port declarations); an input with
// `free_value` is not a port. Schema 1 had no `sim`.
struct IoPortMeta {
  std::string name;
  uint32_t ordinal = 0;  // index into RuntimeInput / the output array
  uint32_t width = 0;
  // Does the emitted model reference this ordinal -- as an `.input` source, or
  // as a `flopQAsync` reset ordinal? An input the design ignores still occupies
  // its ordinal; dropping it would renumber every later port.
  bool used_by_model = false;
  // Not a port of the RTL (decision #8): the free value of an
  // `ordering="none"` read's undefined window. Written only when true.
  bool free_value = false;
};

struct ClockMeta {
  std::string name;
  uint32_t ordinal = 0;  // index into ClockEdges
  bool implicit = false;
};

// A certificate flop by its RUNTIME ordinal (the index into `StateM.flops` /
// `DesignCert.flops`), with the register name the RTL gave it. Proof tools that
// state facts about a design's registers (equalities between two cores, a case
// split on an FSM state) name them through this; the certificate itself carries
// no names. A synthetic memory read register is `<memory>.rd<port>`.
struct FlopMeta {
  std::string name;
  uint32_t ordinal = 0;
  uint32_t width = 0;
  std::optional<std::string> sim;  // lhd sim's name (above); nullopt is JSON null
};

// A certificate memory by its RUNTIME ordinal (the index into `DesignCert.memories`),
// with the RTL name of the array and its shape: address and data width, and the
// depth (DCERT4 `MemoryDesc.depth`; the whole `2 ^ aw` table when the cell gives
// none). `name` follows the flops' naming (a wire's name; read registers are
// `<name>.rd<port>`), `inst` is the cell's instance name, which cgen uses. A tool
// that reads another simulator's memory dump by name (lhd_ckpt import-lhd)
// matches it through these.
struct MemoryMeta {
  std::string name;
  std::string inst;  // the cell's instance name, cgen's name for the array
  uint32_t ordinal = 0;
  uint32_t aw = 0;
  uint32_t dw = 0;
  uint64_t depth = 0;
  std::optional<std::string> sim;  // lhd sim's name (above); nullopt is JSON null
};

struct DesignIoMeta {
  std::string top;
  // `Direct.inputArity`: one past the highest ordinal any source references,
  // taking the max over `.input` sources AND `flopQAsync`'s reset ordinal --
  // which is what Direct.inputArity itself does. A certificate may reference a
  // reset ordinal only through `flopQAsync`; an arity computed from `.input`
  // alone would be too small for it.
  uint32_t runtime_input_arity = 0;
  std::vector<IoPortMeta> inputs;   // declaration order, ordinals and GAPS kept
  std::vector<IoPortMeta> outputs;  // emission order
  std::vector<ClockMeta> clocks;
  std::vector<FlopMeta> flops;       // certificate (runtime) order
  std::vector<MemoryMeta> memories;  // certificate (runtime) order
};

DesignIoMeta build_io_meta(const DesignScan& design, const CertificateIR& cert);
std::string io_meta_json(const DesignIoMeta& meta);

}  // namespace lean_export
