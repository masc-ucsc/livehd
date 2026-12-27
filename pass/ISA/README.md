# LIFT: LiveHD's fast, proved ISA simulators

LIFT stands for Lean ISA simulator, Fast and Trusted.

**What it does.** It runs a program at the level of the ISA, one instruction per step. Spike works
this way. Verilator works cycle by cycle instead.

**Why it can be trusted.** Spike is trusted because it is tested against other simulators. LIFT
comes with proofs:
- its RISC-V simulator is proved equal to Sail's official RISC-V model, instruction by instruction;
- a core's own profile (defined and proved in the core's repository, on LIFT's generic records and
  lemmas) can be proved equal to that model on the core's platform, and the core's RTL against the
  profile; then Sail's model and the core's ports agree, and under a memory that answers every
  request, the core shows every event of Sail's run.

Together these give: LIFT's list of events equals the RTL's, with the RTL's stall cycles removed.
That last theorem is proved once, for every design: a design only has to pass one refinement check
of its own, which the theorem takes as a hypothesis.

**The speed goal.** Faster than Verilator, and as fast as Spike.

## How the pieces fit (RISC-V)

```
                    Sail RISC-V (the official spec), as executable Lean        [Sail/model]
                          ▲  proved equal, per instruction (kernel)
   route 1:         RV32_Arch_Model  (a clean model over BitVec)               [LIFTRV32Sail RV32_Arch_Model]
                          ▲  proved equal (kernel)
                    Fast_Engine  (the simulator: machine words, a tail-recursive loop) [LIFTRV32Sail Fast_Engine]

   M3b:             RV32_Arch_Model on a core's platform (a `Platform` value; the bridge holds there, kernel)
                          ▲  proved equal, step by step, on the core's class (kernel; in the core's repository)
                    a core's profile (its record of port events; in the core's repository)
                          │  refines, event by event (kernel; in the core's repository)
                          ▼
                    a bus-level ISA spec of the core (a certificate)
                          ▲  refined with stuttering (SAT verdict, checked by LiveHD's verified LRAT checker)
                    the core's RTL

   route 2:         RTL of a core ──symbolic run, per instruction class──▶ ILA ──▶ fast code
                    (each class proved equal to the RTL by SAT, the fast code proved equal to the ILA)
```

Route 1 starts from the ISA and is proved down to the RTL. Route 2 starts from the RTL and needs no
ISA spec. The two are compared on speed, proof effort and fidelity.

## Status (2026-12-06)

| milestone | what | state |
|---|---|---|
| M0 | feasibility probes (Sail on Lean 4.36, proof cost, interpreter speed) | done; all go (`Design consequences` below) |
| scaffolding | the folders, prefixes, axiom gates, build and test plumbing | done |
| M1 | Sail's RV32IMC model as executable Lean, with a test oracle | done (`RISCV/Sail_Refined_Simulator/Sail`) |
| M2 | RV32I proved: `RV32_Arch_Model`, `Fast_Engine`, the decoder, every RV32I instruction | M2.1 done: `RV32_Arch_Model` runs, in lockstep with Sail. M2.2 done: `Fast_Engine` (`lift_run`) runs, in lockstep with `RV32_Arch_Model`, 40 to 55 MIPS. M2.3 done: `Fast_Engine` refines `RV32_Arch_Model`, kernel-only. M2.4 done: `RV32_Arch_Model` = Sail on the base integer class, and the decoder on every 32-bit word (`Sail_Refined_Simulator/LIFTRV32Sail/Sail_Bridge`). **Done:** their composition, `fast_eq_sail_on_classI` (`Sail_Bridge/FastSail.lean`): `n` steps of `Fast_Engine` and `n` iterations of Sail's loop end in related states when `RV32_Arch_Model`'s run is ClassI. **Follow-ups done:** the loader and the start (`RV32_Arch_Model.init` and Sail's start sequence related) proved, so the result holds from a program image: `lift_eq_sail_from_image` (`Sail_Bridge/EndToEnd.lean`), for `lift_run`'s selected engine against Sail's start sequence and its loop (Sail's RAM fully filled at the start) |
| M2.5 | one interface for LIFT's simulators (`IsaEngine`) | done: the interface (`Shared/LIFT/Engine.lean`, `formats/isa_engine.md`); RISC-V's engines `fast` (`Fast_Engine`, the same compiled loop) and `arch` (`RV32_Arch_Model` itself), each proved to run `RV32_Arch_Model`'s driver loop; the Sail result stated once for every engine, `engine_eq_sail_on_classI`; `lift_run engine:<name>`; one lockstep harness over any two engines |
| G1 | `ISem`, an IR for what one instruction does, and its first instance | done: the IR and its meaning on any state with an interface (`Shared/LIFT/ISem.lean`); a reifier that reads a model's instructions into `ISem` terms with their proofs (`Shared/LIFT/ISemReify.lean`); RISC-V: the 46 RV32I and M instruction kinds of `RV32_Arch_Model`, and since M4 the 16 CSR and system kinds, each term proved equal to `RV32_Arch_Model.execute` with no assumption (`RISCV/Sail_Refined_Simulator/LIFTRV32Sail/ISemTerms.lean`); route 2's expressions embedded |
| G2 | the bridge to Sail through `ISem`: one simulation theorem for every term, Sail's `execute` proved equal to each term by the reifier's proof | done: the simulation, once for every term, by induction on `Stmt` (`Shared/LIFT/ISemSim.lean`, `Stmt.run_sim`), and its RISC-V instance on Sail's state from M2.4's `Rel` lemmas (`sail_sim`); the reifier's proof for a second model (`Shared/LIFT/ISemBridge.lean`, `isem_bridge`) proves Sail's own `execute` equal to each of the 46 terms on Sail's state, under `Rel` and the side condition (`sail_semOf_sound`, with a control that it refuses wrong terms); composed with G1: `RV32_Arch_Model` = Sail on the `execute` of the 46 kinds (`exec_isem`), **M included, new proved coverage** (`exec_M`) (`RISCV/Sail_Refined_Simulator/LIFTRV32Sail/Sail_Bridge/ISemSail*.lean`). Next: G3 (a compiler from `ISem` to fast code, proved once), `Generator/README.md` |
| G3 | the verified compiler from `ISem` terms to machine-word code, specialized per instruction kind, as a new engine `generated` | done: the compiler and its theorem, once for every term, by induction on `Expr` and `Stmt` from one lemma per operator and the target's interface lemmas (`Shared/LIFT/ISemCompile.lean`, `compileRun_sound`); its RISC-V target on `Fast_Engine`'s state proved against `RV32_Arch_Model` (`RISCV/Sail_Refined_Simulator/LIFTRV32Sail/Generated_Engine/IfaceSound.lean`); the specializer `isem_gen` (`Shared/LIFT/ISemGen.lean`): one plain function per kind with its kernel-checked proof (`gen_NAME.eq`), for the 46 RV32I and M kinds (`Generated_Engine/Funs.lean`); the engine `generated` (`Fast_Engine`'s decoder, the generated functions, `Fast_Engine`'s slow path) with the engine contract (`generatedEngine_sound`), so `lift_run engine:generated` and every end-to-end theorem about the selected engine hold for it; checked against `arch` and `fast` in the quick tier. Default engine still `fast`. **Speed fixes:** the compiled code in continuation style, proved to be the direct code with its continuations (`compileRunK_eq`), so a branch of `generated`'s step ends in the end of a step with the next pc and builds no state record (per kind on a development machine, indicative: a branch not taken from 0.45 to about 1.0 of `fast`); the decoder's immediates used as it computes them, each form's promise proved (`immI_s`, `immU_f`; jal from 0.95 to about 1.0, lui unchanged at 0.91); each kind's register write handed to one join point of the step (the target's state holds one pending write, `CS.regs`; the compiler and its theorems unchanged, `generatedEngine_sound`'s statement unchanged; out-of-line `lean_array_uset` calls in `generated`'s loop 43 -> 9, `fast` 11; lui 0.95 -> 0.99, divu 0.78 -> 0.99; M0's workloads, `generated` 4 to 7% faster). Speed on the server's census: not yet measured (`Generator/README.md`) |
| G4 | proved optimization passes as knobs: one engine composed of an instruction code (`fast`: the hand-written arms; `generated`) and a dispatch (step, decode cache, basic blocks), each pass proved once, every combination by instantiation | the knob engine done: the instruction-code contract, stated once and proved for the hand-written arms (their step is `Fast_Engine.stepF`) and the generated arms (their step is `genStepF`); the step, cache and block dispatches, each proved once over any code with it (`RISCV/Sail_Refined_Simulator/LIFTRV32Sail/Instruction_Code/`, `Step_Dispatch/`, `Cache_Dispatch/`, `Block_Dispatch/`); the selector `lift_run engine:<code>[+<dispatch>]` (`Engine_Knobs.lean`, `knobEngine_sound`), `cached` and `block` its hand instances (`fast+cache`, `fast+block`), and the new engines `generated+cache` and `generated+block`. Speed recovery: the cache and block dispatches end a step in each arm again, as M5b's and M5c's engines did (G4's shared ends cost `fast+cache` and `fast+block` 4 to 5% on `sort`); no statement and no proof changed; `fast+cache` 1.02 to 1.10 times M5b's engine and `fast+block` 0.98 to 1.02 times M5c's on M0's workloads (a development machine, indicative). The speed passes (2026-12-12), each a `@[csimp]` theorem: reads with one bound check and the page borrowed, writes with one bound check, the cache entry in place, per-block fuel; together 1.16 times the binary before them on M0's workloads (geometric mean; `generated+cache` level at 1.00, the other engines 1.06 to 1.33) (the server, census). Since 2026-12-12, each proved: the register file's size in its type (1.14 times the binary before it on M0's workloads, geometric mean) and the engines folded to the profile's `misa` (1.01 times). Since 2026-12-14, each proved: the folding kept for the engines over the hand-written arms only (`generated+block` 1.06 times), and per-block fuel as a target slot, so a run of blocks carries no more values than before per-block fuel (`fast+block` 1.04, `generated+block` 0.99, within the placement spread). Not done: register promotion |
| M3a | the RTL link, generic: one theorem for every design that passes its refinement check | the theorem proved, once for every spec, ISA reference, engine, design and observation map, with the design's check as a hypothesis: `LIFT.fast_rtl_streams` (`Shared/LIFT/RTL.lean`), on the composition lemma `refmap_compose_exec` (`pass/lean/tools/HDLProof/Check/RefMapExec.lean`); for `lift_run`'s engines, `lift_rtl_streams`. Done: its toy instance proved (`pass/lean/tools/tests/fixtures/rtl_theorem_test/RTLTheoremTest.lean`), and in the quick tier a toy design passing its check, its mutant failing it, the theorem applied to the verdicts (`rtl_theorem_test`) |
| M3b | instance A: a core at the bus level, through a bus-level ISA spec | done (2026-12-11): the generic lemmas that state a run's streams as a profile's record of port events (`Shared/LIFT/RTL.lean`), progress under a just memory (`Shared/LIFT/RTLLive.lean`), the platform as a parameter of `RV32_Arch_Model` and the bridge (`RV32_Arch_Model.Platform`, `Sail_Bridge/Rel.lean`), the facts about a step that a run invariant on another platform needs (`Sail_Bridge/StepFacts.lean`), Sail's start on a platform given by the caller (`Sail_Oracle.startSeqOn`), and `lift_lockstep image` (Sail's model against `RV32_Arch_Model` on raw images and a platform given on the command line). A core's profile, its proofs and its RTL link live in the core's repository |
| M3c | instance B: any core with an RVFI commit port, at the commit level | after M3a |
| M4 | RV32IMC with CSRs, interrupts, compressed instructions | all its parts done (C the last); open: the ROM, and a theorem without the run's class as a hypothesis. M proved against Sail: its `execute` (G2, `exec_M`), and runs with M instructions from the step lemma to the end-to-end theorem from a program image (`lift_eq_sail_from_image_classIM`, `RISCV/Sail_Refined_Simulator/LIFTRV32Sail/Sail_Bridge/ClassIM.lean`). Device accesses that succeed (LW, SW at the CLINT and HTIF) proved against Sail, and runs with them from a program image to the program's real end: `lift_run` and Sail's own `loop` stop together at HTIF's `done`, with the same exit code (`lift_eq_sail_to_end_from_image_classIMD`, `Sail_Bridge/ClassIMD.lean`); the ROM not covered (`Rel` relates RAM only). Traps in the step proved against Sail: Sail's trap entry (`handle_exception`: `mcause`, `mepc`, `mtval`, `mstatus`, the privilege, the trap vector) is `RV32_Arch_Model`'s, misaligned and faulting loads and stores are proved, and runs whose steps may trap go from a program image to the program's end with Sail (`lift_eq_sail_to_end_from_image_classIMT`, `Sail_Bridge/Trap.lean`, `Sail_Bridge/ClassIMT.lean`). CSR and system instructions: their `execute` proved against Sail through `ISem` (Sail's CSR access check for every CSR number, its reads, writes and legalizations, MRET's return; `exec_sys`, `RISCV/Sail_Refined_Simulator/LIFTRV32Sail/Sail_Bridge/Csr.lean`, `ISemSailSys.lean`), and as steps: runs of ClassS steps (CSR accesses, ECALL, EBREAK, MRET, WFI, the fences and illegal instructions, besides traps and device accesses) go from a program image to the program's end with Sail (`lift_eq_sail_to_end_from_image_classS`, `Sail_Bridge/ClassS.lean`). Interrupts and fetch faults: a step that takes a pending interrupt (Sail's `handle_interrupt`, through the trap entry) and a step whose fetch fails proved against Sail, and runs with them go from a program image to the program's end with Sail (`lift_eq_sail_to_end_from_image_classSI`, `Sail_Bridge/ClassSI.lean`). Compressed instructions (C): `RV32_Arch_Model` decodes and executes them as Sail does (its RV32 C constructors, its compressed decoder, `execute_C_*` as calls of the base instructions, the 16-bit step), `fast` and `generated` through their slow path, and neither `RV32_Arch_Model` nor any engine ever stops (`try_step_ne_unsupported`, `selectEngine_ne_unsupported`); proved against Sail: the compressed decoder on every parcel (`ext_decode_compressed_eq`), each compressed instruction's `execute` through its base instruction (`exec_C`, G1 and G2 by the base rows), the compressed step, and runs with compressed instructions from a program image to the program's end with Sail (`lift_eq_sail_to_end_from_image_classSIC`, `RISCV/Sail_Refined_Simulator/LIFTRV32Sail/Sail_Bridge/ClassSIC.lean`). Not covered: a compressed parcel fetched while C is off, the ROM |
| M5 | speed: decode cache and basic blocks, each proved | M5b done: the decode cache, as a new engine `cached` (`Fast_Engine`'s state, guards, arms and slow path; an entry per RAM word run, dropped by a store to its word, the whole cache by every slow step; HTIF's `done` tested only after slow steps), proved to run as `Fast_Engine` by a simulation under `CacheOK` (`RISCV/Sail_Refined_Simulator/LIFTRV32Sail/Cached_Engine/Sound.lean`, `run_eq`), so it has the engine contract (`cachedEngine_sound`); `lift_run engine:fast+cache` (since G4; M5b's word `cached` was a deprecated alias until 2026-12-12), the default still `fast`. M5c done: basic blocks over `cached`'s decode cache, as a new engine `block` (a run of blocks goes through branches not taken and into the targets of taken ones; no guard per instruction, the fetch guard being the cache's; one interrupt and fuel budget per run of blocks, from an mtime bound; the counters once at its end; then `cached`'s step), proved to run as `cached` from every state, so as `Fast_Engine` (`RISCV/Sail_Refined_Simulator/LIFTRV32Sail/Block_Engine/Sound.lean`, `run_eq_cache`, `execBlock_sim`), so it has the engine contract (`blockEngine_sound`); `lift_run engine:fast+block` (or `block`, a knob spelling), the default still `fast` |
| M6 | polish: checkpoints, the paged-memory default, format documents, acknowledgements | checkpoints done: `lift-ckpt v1` for the six knob engines, `restore (save m) = .ok m` proved (`RISCV/Sail_Refined_Simulator/LIFTRV32Sail/Fast_Arch_Proof/Ckpt.lean`, `restore_save`), `lift_run ckpt-in:`/`ckpt-out:`, checkpoints resumed across engines in the quick and full tiers; the paged memory is the only memory of every fast engine (since M2.2); `formats/isa_engine.md` §6 and the server's speeds; LIFT's sources in `docs/acknowledgement.html`. Not done: the long tier's weekly speed rows |
| route 2 A-M0..A-M9 | the ILA route on a core's RTL | expression language only |
| transactions | specs for designs other than CPUs | spec shape only |

What exactly is proved today, under which assumptions, and what is only tested or trusted:
`RISCV/Sail_Refined_Simulator/README.md`, section "What is proved, and what is not". Each commit that
changes a theorem updates that section.

## Layout: one folder per ISA, a generator, and the shared parts

```
pass/ISA/
  formats/                                          documents of the formats and interfaces every ISA shares
                                                    (isa_engine.md: the engine interface; isa_desc.md: the
                                                    ISA description's text form)
  Shared/                        prefix LIFT        ISA-independent: byte memory (LIFT.Mem), the engine interface
                                                    (LIFT.Engine: IsaEngine, its contract, the selector), the
                                                    instruction-semantics IR, its reifier, the simulation
                                                    theorem and the bridge tactic (LIFT.ISem*); the ISA
                                                    description format, version 0 (LIFT.Desc: ISem+, the
                                                    seven parts, modules, the check, the reference
                                                    simulator, the text form; a toy ISA as its fixture)
  Generator/                     (no prefix)        generating an ISA simulator (reference model, fast
                                                    interpreter, proofs) from a formal ISA spec, for any ISA:
                                                    the design (G1 to G5); its code so far is LIFT.ISem* (G1, G2)
  RISCV/                                            the RISC-V simulators
    Shared/                      prefix LIFTRV      the RV32 architectural state (LIFTRV.Arch); later decode
                                                    helpers and what both RISC-V routes share
    Sail_Refined_Simulator/      prefix LIFTRV32Sail  route 1, the main one: Sail's Lean RISC-V model (RV32IMC)
                                                    is the reference; a BitVec model `RV32_Arch_Model` is proved equal to
                                                    it, and a fast interpreter `Fast_Engine` is proved equal to `RV32_Arch_Model`
    RTL_Derived_ILA_Simulator/   prefix LIFTRVIla   route 2: an instruction-level abstraction derived from a
                                                    RISC-V core's certificate, checked against the RTL
  Transaction_Level_Simulator/   prefix LIFTTxn     designs other than CPUs: a spec whose step is one
                                                    transaction (caches, MMUs, crypto cores, FPUs)
```

Each folder has a README that says what it holds, how it works, what is proved and what comes
next.

## Words used here

- **ISA simulator:** runs a program one instruction at a time. It has no clock cycles, caches or
  pipeline.
- **Route:** one way to build a proved simulator. It has its own folder and its own Lean prefix.
- **Reference model:** the spec a route is proved against. For route 1 it is Sail's RISC-V model.
- **`Arch_Model`:** a plain model of the ISA over `BitVec`, written for proofs. RISC-V has one per profile:
  `RV32_Arch_Model` (RV32IMC) and `RV64_Arch_Model` (RV64IMAC).
- **`Fast_Engine`:** the simulator itself. It runs on machine words, and its state is passed as loop
  arguments.
- **`ISem`:** an IR for what one instruction does: expressions over the state before it, and
  effects (register, pc, memory, CSR writes; a trap). Each instruction of an ISA is one term, read
  off the reference model by a program and proved equal to it (`Shared/README.md`).
- **Engine:** one simulator behind LIFT's one interface, `IsaEngine` (`formats/isa_engine.md`): it
  loads an image, runs `n` steps, and shows its state as the reference's (`view`). RISC-V's are
  `fast` and `arch`; `lift_run engine:<name>` chooses one. Each proves once that it runs the
  reference, and every result about Sail then holds for it.
- **Profile:** what one run of `Fast_Engine` implements, for example `rv32imc` or `rv32i`
  (`RISCV/Sail_Refined_Simulator/LIFTRV32Sail/ISA_Profile.lean`), or a core's own, a `Profile` value with
  its own reference and engine, defined in the core's repository.
- **Certificate (DCERT4):** a design's netlist as LiveHD exports it for its Lean simulators and
  proofs (`pass/lean`).
- **Bus-level ISA spec:** a certificate (written in Verilog, for example) that defines a core's ISA
  one event at a time: a bus request, or the commit of one instruction. A refinement proof in the
  core's repository shows that the core's RTL refines it.
- **Refinement with stuttering:** the RTL's events equal the spec's events, once the cycles in which
  the RTL makes no progress (stalls) are removed.
- **ILA (instruction-level abstraction):** for each class of instruction, the change it makes to the
  architectural state, read from the RTL.
- **Transaction-level spec:** for a design that is not a CPU, a spec whose step is one request and
  its response.
- **F1 axiom:** a fact about an RTL design that a SAT solver proved. The solver's proof (LRAT) is
  checked by LiveHD's verified checker, and Lean takes the result as a named axiom.
- **Kernel-only:** a theorem checked by Lean's kernel alone, with no native code in the proof.

## Proof policy and trust base

- **LIFT's own theorems are kernel-only.** Each has an `#audit_axioms` line in its prefix's
  `Audit.lean`, which fails the build on any axiom other than `propext`, `Classical.choice` and
  `Quot.sound`.
- **No `bv_decide`:** on this toolchain it needs a native axiom.
- **Facts about an RTL design proved by SAT** (a refinement, an extraction) are named axioms. Each
  records the LRAT proof that LiveHD's verified checker accepted. They are gated where they are used.
- **Tested, not proved:**
  - the RTL → certificate front end (lhd's exporter);
  - the Sail → Lean translation (Sail's Lean backend with LiveHD's patches; one of them emits every
    `while` as a total loop with fuel, so the proofs speak of Sail's own loop, not of a copy);
  - the Lean compiler and runtime.

## Design consequences of the feasibility probes (milestone M0)

- **Sail's full RISC-V model cannot be executable Lean.** Its `instruction` type has 342
  constructors, above Lean's runtime limit of 243. Route 1 uses a module subset (RV32IMC: 68).
- **Sail's generated model compiles** when generated without `--lean-noncomputable`, including its
  decoder. It runs as a test oracle at about 58k instructions/s. Its state is hash maps and a
  monad, so it is a reference, not the simulator.
- **A certificate's text cannot be decoded inside the kernel.** Every attempt ran out of memory.
  Theorems and named axioms about a certificate name its Lean literal module, not `certOf` of its
  text.
- **Translation validation of a spec certificate of about 1,400 nodes is cheap:** about 36 s, standard axioms.
- **The fast interpreter's shape:**
  - the machine's fields are passed as arguments of a total, tail-recursive loop, so each
    instruction compiles to a jump with no allocation;
  - registers are a fixed-size array (an `Array UInt32` in the probe; route 1's `Fast_Engine` has a
    `Vector UInt32 33` read at bounded register numbers, with no bound check, since 2026-12-12);
  - memory is `ByteArray` pages;
  - instructions decode into an inductive type;
  - a decode cache is the base for basic blocks;
  - natives are built with `-DNDEBUG`.

  A probe of this shape ran RV32I at 145–206 MIPS, against Spike's 239–324 MIPS and a small RV32I
  core on Verilator at 0.3–1.1 M instructions/s.
- **Sail's model treats memory as present bytes only.** The proofs state that every RAM byte is
  present, rather than patching the runtime.

## Build and tests

```
cd formal/lean
bash .build-proj.sh                      # every LIFT prefix's Audit module, with its gate lines
bash ../../pass/ISA/RISCV/Sail_Refined_Simulator/Sail/intake/fetch_runtime.sh   # once
lake build LIFTRV32Sail.SailAudit lift_oracle                                      # the Sail model
bash ../../pass/lean/tools/tests/run_tier.sh quick                               # the quick tier
```

- **Prefixes.** Every Lean prefix `.build-proj.sh` can build, and its source root, is listed in
  `formal/lean/Futamura_Projection_Scripts/source_roots.tsv`. The Sail model (`LeanRV32IMC`) and
  its runtime (`Sail`) are lake libraries only. `lean_modules.py`, `.build-proj.sh`,
  `build-opt.sh` and `pass/lean/tools/tests/csimp_gate_check.sh` read it. A new route is one line
  there, plus a `[[lean_lib]]` in `formal/lean/lakefile.toml` for the lake side.
- **`.build-proj.sh`** builds each prefix's `Audit` module and what it imports, with their gate
  lines, and any `sim/*.lean` or `tests/*.lean` under a route.
- **`build-opt.sh`** builds natives. Every driver links exactly its own import closure, whatever is
  built with it, so `lift_run` is the same binary whichever tests share its build folder.
  `NO_DEFAULT_ROOTS=1` also skips building the RTL routes' modules, which a LIFT driver does not import.
- **The quick tier** (`pass/lean/tools/tests/run_tier.sh quick`) covers LIFT's modules through the
  build, the axiom and csimp gates, `no_name_gate.sh`, the Sail model's text and licences, and the
  simulator `Fast_Engine` against `RV32_Arch_Model`, step by step (with a mutant of `Fast_Engine` that must be caught), and
  the engines through their interface (`engine_lockstep_test.sh`: the harness's control, any two
  engines step by step, whole runs by each path `lift_run` takes, the selector), and the `ISem`
  terms against `RV32_Arch_Model` as compiled code on random states (`isem_test.sh`, with four wrong pairs
  that must be caught, and a wrong term the proof step must refuse), and the ISA description format on its
  toy fixtures (`Shared/tests/isa_desc_selftest.sh`). The `ISem` terms are not files: they are made from `RV32_Arch_Model` when the build
  reaches `ISemTerms.lean`, with their proofs.
- **The full tier** builds the Sail model with lake under its axiom gate. It runs the oracle's
  self-test and the oracle on riscv-tests (`RISCV_TESTS`), and regenerates the model byte for byte
  (`SAIL_ROOT`, `SAIL_RISCV`). It runs `lift_run` on riscv-tests, on both engines, and compares its
  commit log with Spike's and sail_riscv_sim's (`SPIKE`, `SAIL_SIM`).

## Adding an ISA or a route

- **A new ISA:** a folder beside `RISCV/` (for example `ARM/`).
  - It gets a `Shared/` folder for its architectural state and one folder per route.
  - Each Lean folder gets a prefix: a line in `source_roots.tsv`, a `[[lean_lib]]` in the
    lakefile, an `Audit.lean` with its gate lines, and a README.
  - Add its `Audit` module to `.build-proj.sh`'s roots.
- **A new route for an existing ISA:** a folder under that ISA, with the same four parts.
- **A reference model from outside** (like Sail's): vendor it only with a licence that allows it,
  record its intake (sources, commands, patches, checks), and credit it in
  `docs/acknowledgement.html`.

## Rules

- **No firmware or OS image lives in this repository.** Test programs are assembled in Lean at test
  time, or come in through environment variables (`RISCV_TESTS`, `SPIKE`, `SAIL_SIM`).
- **Third-party code:** the generated Sail model is vendored with its BSD-2-Clause licence. lean-sail
  has no licence file, so it is fetched at a pinned commit and patched at build time.
- **Downstream simulator repositories port from LiveHD.** LiveHD never names them
  (`no_name_gate.sh`).
