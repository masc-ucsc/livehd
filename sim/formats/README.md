# Simulation file formats

Every file format LiveHD's simulators write or read, in one list. There are two families:

- the native simulator behind `lhd sim` (the `sim/` packages and `pass/lnast_llvm`);
- the Lean simulators (`pass/lean/tools`, `pass/ISA`).

The native formats are documented in this folder, from the code. The Lean formats are documented
beside their code, and the tables below link to them. Those docs stay where they are because tests
read them: the quick tier's `engine_example` (`pass/lean/tools/tests/run_tier.sh`) diffs a listing
in `pass/lean/tools/formats/engine.md`.

Each row names the code that writes the file and the code that reads it. When a doc and the code
disagree, the code is right: fix the doc.

## Native simulator

| File | What it holds | Written by | Read by | Version | Doc |
| --- | --- | --- | --- | --- | --- |
| `<stem>.dut.json` | One DUT: its objects, kernel schedule, ports, registers, memories and their state words | `write_dut` (`sim/dut/descriptor.cpp`), called by `emit_sim` (`sim/dut/lnast_sim.cpp`), and by the standalone `lhd pass lnast-llvm` as `kernel.dut.json` | `read_dut` (`sim/dut/descriptor.cpp`), called by `lhd_simrt`, the compile cache and `lnast_llvm_run`; `lhd_ckpt import-lhd` | `schema_version` 2, `kind` `sim_dut`; `layout_version` 1, the state layout's | [dut.md](dut.md) |
| `drv.tb.json` | The testbench: its tests, their parameters, state and frame sizes, DUT instances, and the assert, print, string and unknown-literal tables | `emit_elaborated` (`sim/tb_llvm/elaborated.cpp`) | `lhd_simrt`; `sim::run` (`sim/driver/run.cpp`); `lhd_ckpt import-lhd` | `schema_version` 4 (`prp_tb::kNullableCheckpointSchema`), `kind` `sim_tb` | [tb.md](tb.md) |
| `drv.tb.o`, `drv.tb.trace.o` | The testbench's native object, and the one a replay runs | `emit_elaborated`, through `emit_object` (`sim/tb_llvm/sim_tb_module.cpp`) | `lhd_simrt`, through OrcJIT | the `Rt` struct in `sim/runtime/tb_abi.hpp` | [tb.md](tb.md) |
| DUT kernel objects (`*.llvm.o`) | Kernels `void k(uint64_t* state, void**)` over the DUT's state words | `pass/lnast_llvm` (`Cgen_llvm`), called by `emit_sim` | `lhd_simrt`, through OrcJIT; `lnast_llvm_run` (the standalone `kernel*.llvm.o`, named by `kernel.dut.json`) | named by `<stem>.dut.json` | [dut.md](dut.md#the-kernel-schedule) |
| `ckpt/<test>/c<cycle>/` | A checkpoint: `state.bin`, `frame.bin`, `meta.json`, `complete` | `checkpoint_cb`, `write_checkpoint_files` (`sim/runtime/lhd_sim_llvm_rt.cpp`) | `compatible_checkpoints`, `restore_checkpoint` (same file); `lhd_ckpt import-lhd` | `layout_version` 1 in `meta.json`; matched by design identity and sizes | [ckpt.md](ckpt.md) |
| `sim_tests.json` | Each test's result, from `--result-json` | `lhd_simrt`'s `main` | `sim::run` (`sim/driver/run.cpp`); `replay_run` (`--replay-results`) | none | not yet |
| VCD | Waveforms from a replay: one scope per DUT instance, the clocks, then every field but memories by its name (dots as nested scopes), after each edge | `vcd_begin`, `vcd_sample` (`sim/runtime/lhd_sim_llvm_rt.cpp`) | waveform viewers | VCD | [vcd.md](vcd.md), the layout both simulators write |
| `TRACE` lines | `lnast_llvm_run`'s output: `TRACE <cycle> name=value ...`, one line per cycle, after the edge | `lnast_llvm_run` (`main`) | `pass/lnast_llvm/tests/lnast_llvm_diff_test.sh` | none | [trace.md](trace.md); the header comment of [`lnast_llvm_run.cpp`](../../pass/lnast_llvm/lnast_llvm_run.cpp) |

The rule that places a memory's entries in state words is `Native_array_layout` in
[`core/sim_native_abi.hpp`](../../core/sim_native_abi.hpp), version `native_layout_version` (1).
`write_dut` records each memory's layout by it, and its version, in `<stem>.dut.json`
([dut.md](dut.md#where-a-value-lies)); a checkpoint's `meta.json` records the version too.
The same header defines `Native_state_image`, an object's state descriptor with ABI number
`native_state_abi` (1): `Cgen_llvm::encode_kernel` writes it and `Native_objects::instantiate`
(`core/sim_native_rt.cpp`) reads it.

Not listed: files private to one tool, such as the `*.llvm.k` reuse sidecars `emit_sim` keeps beside
the objects and the kernel profile `eval_kernels.txt` (`read_kernel_profile` in
`sim/tb_llvm/sim_tb_module.cpp`).

## Lean simulators

| File | What it holds | Written by | Read by | Version | Doc |
| --- | --- | --- | --- | --- | --- |
| `<top>.dcert` | A design certificate: the design the Lean simulators and proofs take | `Pass_lean::emit_for_graph` with `lean_export::render_dcert` (`pass/lean/Exporter/Frontend/pass_lean.cpp`), in `verified_compiler` mode | `CertIO.loadCert`, `CertIO.readCertChecked` (`formal/lean/LeanSemanticPrimitives/Compiler/CertIOCodec.lean`) | DCERT4. DCERT3 is refused (`dcert_upgrade` converts it); DCERT1 is refused | [engine.md, section 5](../../pass/lean/tools/formats/engine.md#certificates-dcert4-only) |
| `<top>_io.json` | A certificate's ports, flops and memories by ordinal, with their names and widths, and each flop's and memory's `sim`: the name `lhd sim` gives it (its `<stem>.dut.json` field), computed by `lhd sim`'s own rules (`graph/sim_names.hpp`) | `lean_export::io_meta_json` (`pass/lean/Exporter/Frontend/design_io_meta.cpp`), in the same pass | `IoMeta.load` (`pass/lean/tools/HDLProof/Run/IoMeta.lean`); `lhd_ckpt import-lhd` | `schema_version` 2 (1 had no `sim`) | the header comment of [`design_io_meta.hpp`](../../pass/lean/Exporter/Frontend/design_io_meta.hpp); [engine.md](../../pass/lean/tools/formats/engine.md) |
| checkpoint | One design state at one cycle; every route writes the same bytes | `Ckpt.render` (`formal/lean/LeanSemanticPrimitives/Compiler/Ckpt.lean`), through the routes and `lhd_ckpt` | `Ckpt.parse`, `Ckpt.validate`, `Ckpt.restore` (same file) | `lhdcert-ckpt v1` | [ckpt.md](../../pass/lean/tools/formats/ckpt.md) |
| bind file | How `cert_run` drives a design and serves its memory buses | by hand | `Bind.parse` (`pass/lean/tools/HDLProof/Run/Host.lean`); `Run/Loop.lean` runs it | `bind v1` | [bind.md](../../pass/lean/tools/formats/bind.md) |
| stimulus, edge schedule | Input values per cycle; which clocks fire per cycle | by hand; `cert_run trace:<dir>` writes `inputs.stim` and `edges.edges`; `sim_compare.py stim` writes an `lhd sim` VCD's inputs ([vcd.md](vcd.md#the-inputs-of-a-native-vcd-as-a-stimulus)) | `parseStim`, `parseEdges` (`pass/lean/tools/HDLProof/Run/Stim.lean`) | `stim v1`, `edges v1` | the module comment of [`Stim.lean`](../../pass/lean/tools/HDLProof/Run/Stim.lean); [run.md](../../pass/lean/tools/formats/run.md) |
| `STEP` lines (`steps.trace`) | Each cycle's outputs, before the edge | `cert_trace`, `cert_run`, `traceMain` (`pass/lean/tools/HDLProof/Run/Trace.lean`) | compared line by line between routes | none | [trace.md](trace.md); the module comment of [`Trace.lean`](../../pass/lean/tools/HDLProof/Run/Trace.lean); [run.md](../../pass/lean/tools/formats/run.md) |
| `cert_run` output | The summary and `RESULT:` lines, and the `trace:<dir>` files | `cert_run` (`pass/lean/tools/sim/cert_run.lean`) | people and tests | none | [run.md](../../pass/lean/tools/formats/run.md) |
| VCD | `lhd sim`'s layout: the clocks, the inputs, the outputs and the flops by their `sim` name, in one `top` scope, after each edge | `Vcd.create`, `Vcd.sample` (`pass/lean/tools/HDLProof/Run/Vcd.lean`), sampled by `cert_run vcd:` | waveform viewers | VCD | [vcd.md](vcd.md); the module comment of [`Vcd.lean`](../../pass/lean/tools/HDLProof/Run/Vcd.lean) |
| LIFT run and lockstep lines | The line every ISA engine prints through `lift_run`, and the lockstep harness's lines | `lift_run` (`pass/ISA/RISCV/Sail_Refined_Simulator/sim/lift_run.lean`), the lockstep harness | people and tests | none | [isa_engine.md, section 5](../../pass/ISA/formats/isa_engine.md#5-the-output-formats) |
| LIFT commit log | One line per retired instruction, in Spike's `--log-commits` syntax | `lift_run <elf> log:commits:<file>` (`Fast_Engine.commitLineOf`) | the route's `tests/commit_diff.py` and `tests/engine_riscv_tests.sh` | none | [commit_log.md](../../pass/ISA/RISCV/Sail_Refined_Simulator/formats/commit_log.md) |
| LIFT checkpoint | The state of `Fast_Engine` (`M`), shared by the six knob engines: the registers, counters, CSRs, HTIF and the written pages | `Fast_Engine.Ckpt.save` (`pass/ISA/RISCV/Sail_Refined_Simulator/LIFTRV32Sail/Fast_Engine/Ckpt.lean`), `lift_run ckpt-out:<file>` | `Fast_Engine.Ckpt.restore` (same file), `lift_run ckpt-in:<file>`; `restore (save m) = .ok m` proved (`Fast_Arch_Proof/Ckpt.lean`) | `lift-ckpt v1` | [isa_engine.md, section 6](../../pass/ISA/formats/isa_engine.md#6-checkpoints) |
| Engine interfaces (not a file) | What an engine is on each side: the Lean core `Sim.Engine_Core`, the RTL `Engine σ`, LIFT's `IsaEngine`, and the native `Native_state_image`, `Native_instance` and `Rt`, field by field, with the one Lean lockstep harness | `formal/lean/LeanSemanticPrimitives/Sim/Engine_Core.lean`, `Sim/Engine_Lockstep.lean`; `core/sim_native_abi.hpp`, `sim/runtime/tb_abi.hpp` | every Lean engine's instance (`Compiler.Engine.toEngineCore`, `LIFT.IsaEngine.toEngineCore`), the lockstep harnesses | none | [engine-interfaces.md](engine-interfaces.md) |

Two interfaces, not files, are documented beside them: the RTL engine `Engine σ`
([engine.md](../../pass/lean/tools/formats/engine.md)) and LIFT's `IsaEngine`
([isa_engine.md](../../pass/ISA/formats/isa_engine.md)). LIFT's checkpoint format, `lift-ckpt v1`
(milestone M6), is in the table above.

[`refmap.md`](../../pass/lean/tools/formats/refmap.md), in the same folder as the Lean formats, is
a proof format (`sym_refmap`'s refinement maps), not a simulation one.

## Known duplication

The `sim/` reorganization's audit found the same facts or mechanisms written more than once. This
is each item's status after the reorganization's phases, then the details. "By design" means the
two copies serve different flows on purpose and merging them would change an output, a refusal or
a proof's shape.

| # | Duplication | Status | What remains |
| --- | --- | --- | --- |
| 1 | The state-layout rule | **Resolved** (Phase 2) | Nothing: one rule; `read_dut` only checks recorded values against it |
| 2 | Descriptions of a compiled design's interface | **Partly resolved** (Phase 3) | Two files by design (`dut.json` by state word, `_io.json` by certificate ordinal), joined by one identity per element; the third (`kernel.json`) is retired |
| 3 | VCD writers | **Partly resolved** (Phase 4) | One layout; still two writers (C++ and Lean), by design |
| 4 | Stimuli and trace formats | **Bridged, not unified** (Phase 4) | Both stimulus forms and both trace formats stay (their tests compare them byte for byte); a converter and a comparison tool connect them |
| 5 | The walkers' pre-lowering | **Partly resolved** (Phase 5) | One memory-port numbering; loops, reductions, hierarchy, memory refusals and undefined reads differ by design |
| 6 | The Lean specializers (`ReifyGen`, `ISemGen`) | **Not a duplication** (Phase 6a) | Different mechanisms by design; the shared part, the axiom gate, was already one |
| 7 | Engine interfaces and lockstep harnesses | **Partly resolved** (Phase 6b) | One Lean core engine (`Sim.Engine_Core`, its contract stated once) that both Lean structures map into, and one lockstep harness with the four harnesses as its instances; three structures stay by design (the native ABI, RTL's `Engine σ` with `peek?` and `reload`, LIFT's `IsaEngine` with its run with a budget), related field by field in [engine-interfaces.md](engine-interfaces.md) |

1. **The state-layout rule. Resolved (Phase 2).** `Native_array_layout` in
   `core/sim_native_abi.hpp` is the rule, version `native_layout_version`; the kernels
   (`Cgen_llvm`), the runtime (`put`) and `write_dut` use it, and `read_dut` checks a descriptor
   against it. `lhd_ckpt` used to re-derive it (`storeBits` and a packed-stride test in
   `readSnapState`, `pass/lean/tools/sim/lhd_ckpt.lean`), so a change to the C++ rule would have
   made the importer misread without an error. Since Phase 2, `write_dut` records each memory's
   storage width, packed flag, stride and words, and the layout version, in `dut.json`;
   `lhd_ckpt import-lhd` takes the stride from there and refuses a layout version it does not know.
2. **Descriptions of a compiled design's interface. Partly resolved (Phase 3): two files by design, one identity.**
   `<stem>.dut.json` (by state word) and `<top>_io.json` (by certificate ordinal;
   `lean_export::io_meta_json`, `pass/lean/Exporter/Frontend/design_io_meta.cpp`). They name each
   state element with one identity: `dut.json`'s field `name`, which `lhd sim` shows users, and
   `_io.json`'s `sim` (schema 2), computed by the same naming functions
   (`graph/sim_names.hpp`, [dut.md](dut.md#identity)). Ports have the same `name` in both.
   `lhd_ckpt import-lhd` matches native and Lean checkpoints by it, hierarchical designs included
   (the Lean [ckpt.md](../../pass/lean/tools/formats/ckpt.md#importing-an-lhd-sim-checkpoint));
   before, it matched by the exporter's own names, which differed for a register named with a
   leading `_`, a synchronous read's register and a pipeline stage. There were three
   descriptions: Phase 2 replaced the standalone flow's `kernel.json` (by state word, written with
   stream output, no version) with `dut.json`. Traces are Phase 4's: a `STEP` line's outputs map
   to native `TRACE` names through `_io.json`'s output `name`.
3. **VCD writers. Partly resolved (Phase 4): one layout, two writers by design.** Native: `vcd_begin` and `vcd_sample` in
   `sim/runtime/lhd_sim_llvm_rt.cpp`. Lean: `pass/lean/tools/HDLProof/Run/Vcd.lean`, which wrote
   ports only, in one `top` scope, before the edge. Both now write [vcd.md](vcd.md)'s layout,
   `lhd sim`'s: the clocks, then the ports and the state by `lhd sim`'s names, sampled after the
   edge. The writers stay two (C++ and Lean); the layout is one.
4. **Stimuli and trace formats. Bridged, not unified (Phase 4).** The Lean tools read `stim v1`
   and `edges v1` (`HDLProof/Run/Stim.lean`) and print `STEP` lines (`HDLProof/Run/Trace.lean`).
   The native simulator takes its inputs from a compiled Pyrope testbench, and `lnast_llvm_run`
   from a closed-form stimulus with `TRACE` lines. Each line format stays, since its own tests
   compare it byte for byte; [trace.md](trace.md) states the instant each samples (`STEP` before
   the edge; `TRACE` and both VCDs after it) and how the instants relate. An `lhd sim` VCD's inputs
   become `stim v1` (`pass/lean/tools/scripts/sim_compare.py stim`, [vcd.md](vcd.md)), and
   `sim_compare.py diff` compares a native and a Lean run cycle by cycle, not only through
   checkpoints.
5. **The walkers' pre-lowering. Partly resolved (Phase 5): one memory-port numbering; the rest
   differs by design.** Three C++ walkers read an LGraph:
   - `pass/lg2lnast`, for the native kernels of `lhd sim`;
   - pass.lean's `scan_design`, for the certificates;
   - `inou/cgen`, for Verilog.

   Each step's semantics is one implementation in `graph/`, called by every walker that does the
   step:
   - a compact loop becomes one instance per iteration with `graph_util::materialize_occurrence`
     (`occurrence_materialize.hpp`);
   - instances are spliced with `inline_sub_instance` and `Host_inliner` (`inline_sub.hpp`);
   - Rxor and Popcount become `Get_mask` bits joined by an Xor or Sum tree with
     `lower_counted_reductions_copy` (`reduce_lower.hpp`; pass.lean, pass.isabelle). The bit count
     comes from `reduction_count`;
   - a memory's port numbering and its `fwd` and `undef` rows come from `memory_accesses`,
     `memory_read_output` and `Memory_forwarding_row` (`memory_ports.hpp`). lg2lnast and cgen use
     them, and pass.lean since Phase 5;
   - state names come from `sim_names.hpp`.

   Which steps a walker runs differs on purpose, so the native and the Lean simulators see
   different lowered designs of one LGraph:
   - **Loops.** pass.lean realizes every rolled loop and splices each iteration into the top
     (`loop_realize.hpp`), because the scan needs flat logic. `lhd sim` expands only a loop whose
     body holds state, into instances (`sim/dut/lnast_sim.cpp`). It keeps any other loop one `for`,
     and the kernel keeps it a loop, for speed (`pass/lg2lnast/README.md`). cgen writes one
     instance per iteration, read from the loop's occurrences, with no graph rewrite.
   - **Reductions.** pass.lean expands them. lg2lnast and cgen keep the native operator.
   - **Hierarchy.** `lhd sim` keeps instances, each module its own kernel. pass.lean refuses a
     Sub, so a hierarchical design is exported after `--set compile.flatten=true`.
   - **Memories.** Which port blocks count, and what is refused, are each flow's own:
     - lg2lnast skips a block that has no addr, din or enable, even when it has a clock.
       pass.lean counts such a block as a write port unless the cell is whole-array, and refuses
       it.
     - pass.lean also refuses a non-constant `rdport` and a port without an enable.
   - **Read-during-write with ordering `none` (`undef`).** Each simulator reads a legal answer,
     but a different one. The native kernel reads the committed contents. The certificate takes
     the undefined bits from a free input, so a Lean run reads whatever that input carries. A
     native-against-Lean comparison (`sim_compare.py diff`) of a run where such a collision
     happens may therefore disagree without either side being wrong.

   Making any of these the same would change the native kernels, `dut.json` or what `lhd sim`
   accepts, or the certificates.
6. **The Lean specializers. Not a duplication (Phase 6a).** LIFT's `isem_gen`
   (`pass/ISA/Shared/LIFT/ISemGen.lean`) partially evaluates the `ISem` compiler as a Lean `Expr`
   and the kernel checks each generated function by `rfl`. The RTL route's `reify_design`
   (`formal/lean/LeanSemanticPrimitives/Compiler/ReifyGen.lean`) runs a proved function,
   `compileDesign`, on a data IR and ties each design's model to it by tactic proofs
   (`ReifyProof.lean`). They share the overall shape, not a mechanism: about three lines of logic
   are common, and moving either onto the other's mechanism would change every declaration it
   emits. The one shared piece, the axiom check, was already one (`AxiomGate`: `#audit_axioms`,
   `audit_axioms`, `d3_proof_gate` and `auditOrThrow` all use its walk, and one allowed-axiom
   list). Phase 6a also put the RTL side's seven copies of "evaluate the certificate, then
   `compileDesign`" into one helper (`residualOf`).
7. **Engine interfaces and lockstep harnesses. Partly resolved (Phase 6b): one Lean core and one
   lockstep harness; three structures by design.** The native runtime (`Native_state_image` and the
   `Rt` ABI, `core/sim_native_abi.hpp`, `sim/runtime/tb_abi.hpp`), the Lean RTL engines (`Engine σ`,
   [engine.md](../../pass/lean/tools/formats/engine.md)) and LIFT's engines (`IsaEngine`,
   [isa_engine.md](../../pass/ISA/formats/isa_engine.md)) each define load, run, view and statistics
   their own way. Since Phase 6b:
   - both Lean structures map into one core structure, `Sim.Engine_Core`
     (`formal/lean/LeanSemanticPrimitives/Sim/Engine_Core.lean`: name, load, one step with an input,
     an output or a stop, the counting step, view, log line, checkpoint bytes), through
     `Compiler.Engine.toEngineCore` and `LIFT.IsaEngine.toEngineCore`. Its contract and what follows
     (a run is the reference's run; two engines with the contract take the same step) are stated
     and proved once; each side's contract gives the core's, and RTL's run theorems are proved from
     it;
   - one lockstep harness (`Sim/Engine_Lockstep.lean`) has the four harnesses as its instances:
     `cert_run lockstep:<route>`, LIFT's `EngineLockstep` (and through it `Fast_Engine/Lockstep`),
     and the Sail oracle's `lift_lockstep`; their outputs are unchanged.

   What stays, by design: the two Lean structures keep their own fields and names (a structure
   extending the core would change every statement that names a field, and add a load to every
   field access in the run loops), because each has entry points the other lacks: RTL's `peek?`
   and `reload` (closed loops, compaction), LIFT's run with a budget (the whole budget in one
   call). The native interface stays separate: it is C++ over state words, with no contract.
   [engine-interfaces.md](engine-interfaces.md) says, field by field, what of the core each has.
