# LIFT, RISC-V route 1: Sail's model refined into a fast interpreter (prefix `LIFTRV32Sail`)

The main route. It turns the official RISC-V spec into a fast simulator, and proves each step of
the way.

This README is about RV32 (prefix `LIFTRV32Sail`). The route's second ISA configuration, RV64IMAC with Machine,
Supervisor and User modes and Sv39 (milestone G5c, prefix `LIFTRV64Sail`), has its own README with its own "What is
proved, and what is not": `README_RV64.md`.

## What is proved, and what is not

Kept current: any commit that adds, widens or narrows a theorem, or removes an assumption, updates
this section in the same commit. Status on 2026-12-06 (milestones M2.5, G1 and G2; Sail's `loop`
total since the Sail backend patch 0002; the loader and the start proved, and the end-to-end
theorem from a program image; since G2, `RV32_Arch_Model` = Sail on the `execute` of every `ISem` kind, M
included; since M4's first slice, M in the step and run theorems: a run of ClassI and M steps equals
Sail's, from the step to the end-to-end theorem; since M4's device accesses, the loads and stores
that succeed on the CLINT or HTIF, and with them the program's end: from a program image to HTIF's
`done`, `lift_run` and Sail's own `loop` end together, with the same exit code; since M4's traps,
Sail's trap entry, the loads and stores that trap (misaligned, or refused by a device, or to no
device), and runs whose steps may trap, to the program's end; since M4's CSR and system instructions,
`ISem` has the privilege, the CSR access check, CSR reads and writes at a computed number, the return
from a trap handler and three more outcomes, and `RV32_Arch_Model` = Sail on the `execute` of the CSR
instructions, ECALL, EBREAK, MRET, SRET, WFI, FENCE.I, FENCE.TSO, the reserved fences and ILLEGAL, under
`Rel` alone: Sail's CSR access check for every CSR number, its reads and writes with their
legalizations, and MRET's return, each equal to `RV32_Arch_Model`'s; and these instructions in the step: a step
that is illegal, returns ECALL's `Trap` or waits (WFI) is one `RV32_Arch_Model` and Sail take alike, and runs of
ClassS steps, which may also access CSRs, return with MRET, call the environment, take a breakpoint or
wait, equal Sail's from a program image to the program's end; since M4's interrupts and fetch faults, a
step that takes a pending interrupt and a step whose fetch fails (a misaligned pc, a fetch in a device's
region, or where there is no device and no memory) are steps `RV32_Arch_Model` and Sail take alike, and runs of
ClassSI steps (ClassS steps, steps that take an interrupt, steps whose fetch fails) equal Sail's from a
program image to the program's end; since G3, a compiler from `ISem` terms to
machine-word code over `Fast_Engine`'s state, proved once for every term, its code specialized per kind,
and the engine `generated` made of it, with the engine contract; since M3a, the RTL link stated once for
every spec, ISA reference, engine, design and observation map: an engine's event streams equal a
design's when the design passes its refinement-map check and the reference refines the same spec;
its toy instance proved, and checked on a toy design and its mutant in the quick tier; since M3b (2026-12-11),
the generic lemmas that state a run's streams as a reference's own record of port events (a core's profile
and its RTL link are its repository's); since G3's
speed fixes, the compiled code in continuation style, proved to be the direct code with its
continuations, so that each branch of `generated`'s step ends in the end of a step as `fast`'s does, and the
decoder's immediates used as the decoder computes them, sign-extended or in place, each form's
promise proved for the decoder, and each kind's register write made in one place, the step's end, as
`fast` makes it; since M4's C slice, the compressed instructions run in `RV32_Arch_Model` and every
engine as Sail runs them, `RV32_Arch_Model` and no engine ever stops at one, `RV32_Arch_Model`'s compressed decoder equals
Sail's on every parcel, each compressed instruction's `execute` equals Sail's (through its base
instruction's `ISem` row), and runs of ClassSIC steps (ClassSI steps and compressed steps) equal Sail's
from a program image to the program's end; since M5b, the engine `cached`, `Fast_Engine` with a decode cache
and HTIF's `done` tested only after slow steps, proved to run as `Fast_Engine` (a simulation under
`CacheOK`), so it has the engine contract and every theorem about the selected engine covers it;
since M5c, the engine `block`, basic blocks over `cached`'s decode cache with the guards, the interrupt
test, the fuel test and the counters once per run of blocks, proved to run as `cached` from every
state, so as `Fast_Engine`, with the same consequences; since G4, one engine composed of two knobs, the
instruction code (`fast`: `Fast_Engine`'s hand-written arms; `generated`) and the dispatch (`step`, `cache`, `block`):
what a dispatch needs from a code stated once as a contract and proved for both codes, the decode cache and
the basic blocks each proved once over any code with it, so `cached` (now `fast+cache`) and `block` (now
`fast+block`) are instances, and the new engines `generated+cache` and `generated+block` have the engine contract
by instantiation, with every theorem about the selected engine; since M3b (2026-12-11), the
bridge over any platform (`Machine.plat`, every statement about the LIFT platform unchanged), a compressed
parcel with C off as a step `RV32_Arch_Model` and Sail take alike, the facts about a step that a run invariant on
another platform needs, and Sail's start on a platform given by the caller (`startSeqOn`); since G5a (2026-12-12), `RV32_Arch_Model`'s instruction
bodies are generated from Sail: the reading of Sail's own `execute_*` into `ISem` writes the 90 terms of a
generated module, checked against the reading in the bridge's build, `RV32_Arch_Model.execute` runs them, Sail's
`execute` on each kind equals its term (the reading's proof), and M2.1's hand-written bodies stay as a
cross-check proved equal to the terms; no theorem statement changed; since 2026-12-12, the
register file's size in its type (`Regs`, `Vector UInt32 33`) and register numbers with their bound (`Reg`),
so a register read or write has no bound check, every proof that reads or writes registers restated on them,
the engines' contracts and the theorems above them unchanged; and the loops of the three engines over the hand-written arms folded to
the profile's `misa` (since 2026-12-13, those engines only: the generated arms' engines keep their own loops), entered when the state's `misa` is the profile's and left after a slow step that changes it,
each equal to the engine's loop as a `@[csimp]` theorem, no statement changed; and since M3c (2026-12-13), the commit
level: a profile's commit spec, one per profile, a reference's run refining it and obeying its memory through a
certificate of it (generic), and certgen's certificates with their translation validation and bit-vector model
(generic); a core's profile at commit level, its certificate's proof and its RVFI map are its repository's.
LiveHD's own tests no longer exercise the commit level end to end: the toy instance left LiveHD on 2026-12-13,
a larger design will be added to the CI later, and today a core's own repository exercises it; and since
2026-12-22, the engine `arch` in time linear in a run's length: the bytes each step stores folded into a page
table, the frame of each instruction table and the fold proved for every machine and step, `arch`'s contract
with no invariant as before; and since 2026-12-24, `arch`'s step gives the bytes of its store itself, from the
instruction it decoded (`Arch_Engine.driverStepFP`, the driver step written in three parts), instead of a second
fetch and decode, its step and its frame proved, `arch`'s contract unchanged).

| claim | status | where |
|---|---|---|
| **`RV32_Arch_Model`'s instruction bodies are read off Sail's own `execute`** (G5a): the reading (`pass/ISA/Shared/LIFT/ISemRead.lean`, configuration `sailRead`) reads Sail's `execute` on each of the 62 kinds of G1's table and the 28 compressed kinds into an `ISem` term; the terms are a generated module (`ISemTerms.lean`, `pass/ISA/Generator/gen_isem_terms.py`), and `RV32_Arch_Model.execute` is the term of `semOf i` (or `semOfC i`) run by `archRun`; on the instructions no decoder makes and no term covers (a load or store of a width other than 1, 2 or 4 bytes, LWU, the four `mul_op` forms the decoder never gives, `C_UNSUPPORTED`) it is M2.1's hand-written body | **checked** in the bridge's lake build (every term of the module is the reading: `isem_read_table`, the build fails otherwise) and **tested** byte for byte (`tests/bridge_test.sh`: the module is what the script writes); the reading itself is not trusted. 56 of the 62 terms are G1's node for node (so `generated`'s 46 functions are unchanged); the six CSR terms read the CSR where Sail does. G1's theorems hold by definition, same statements (`semOf.sound`, `execute_eq_isem`, `sem_<NAME>.eq`, `archTable_sound`) | `ISemTerms.lean` (generated), `RV32_Arch_Model/Exec.lean`: `execute`, `semOfC.sound`; `Sail_Bridge/ISemSailRead.lean` |
| **Sail's `execute` on each generated term**: under `Rel` and the reading's side condition `ReadSide` (an even jump target; a load or store in RAM, at a device register, misaligned or faulting; a compressed instruction's is its base instruction's), Sail's `execute` is the kind's term run on Sail's state | **proved** (G5a) by the bridge's proof run on each reading (`sail_read.<NAME>`, 83 kinds: RV32I, M, the system instructions but MRET, and the compressed instructions); MRET and the six CSR kinds by `ISemSailSys.lean`'s theorems (MRET's trap return under `Rel` and the CSR kinds' case splits on the access check and the source register given by hand, as in G2); by the dispatches `sail_semOf_read`, `sail_semOfC_read` | `Sail_Bridge/ISemSailRead.lean`, `Sail_Bridge/ISemSailReadCfg.lean` (`ReadSide`, `Rel.vmem_read_acc`, `Rel.vmem_write_acc`) |
| **The cross-check**: M2.1's hand-written bodies (`execute_hand`) equal the generated terms on every row, so `execute = execute_hand` on every instruction; the proofs written against the hand-written bodies (M2.3, M2.4's per-family lemmas, a core profile's proof against `RV32_Arch_Model`) go through this equation | **proved** (G5a), G1's proof procedure per row (`isem_prove_terms`); **tested** on random machines (`tests/isem_test.sh`: `execute_hand` against each row's term) | `RV32_Arch_Model/Exec.lean`: `execute_hand_eq_isem`, `execute_hand_eq_isemC`, `execute_eq_hand`; `RV32_Arch_Model/Exec_Hand.lean`; `Sail_Bridge/Instr.lean`: `execRel_hand` |
| `Fast_Engine` equals `RV32_Arch_Model` at every step, for every instruction `Fast_Engine` runs (its fast path and its slow path), over any number of steps, and from the start state | **proved** (M2.3). From a loaded image with no assumption: `run_load` (the loader proved, below); `run_init` keeps M2.3's form for any well-formed pages (`PagesOK`) | `LIFTRV32Sail/Fast_Arch_Proof/ArchFast.lean`: `step_view`, `runN_view`, `loop_eq_runN`, `run_init`; `Fast_Arch_Proof/Loader.lean`: `Fast_Engine.run_load` |
| `RV32_Arch_Model`'s decoder equals Sail's on every 32-bit instruction word | **proved** (M2.4) | `Sail_Bridge/Decode.lean`: `ext_decode_eq` |
| **`RV32_Arch_Model`'s compressed decoder equals Sail's on every 16-bit parcel**: under `Rel`, Sail's `ext_decode_compressed` returns the image of `RV32_Arch_Model.ext_decode_compressed` when Zca is on (`misa.C`) and `C_ILLEGAL` when it is off, and keeps the state | **proved** (M4: C), for all 2^16 parcels, by M2.4's method (split on the fields both decoders compare, evaluate both) | `Sail_Bridge/DecodeCmp.lean`: `ext_decode_compressed_eq` |
| **The compressed instructions' `execute`, G1 and G2**: `RV32_Arch_Model.execute` on each of the 27 compressed kinds is its base instruction's `ISem` term run on `RV32_Arch_Model`'s machine (`execute_C_eq_isem`; the base instruction `expandC` is the call in its `execute_C_*`, and every one has a row: `semOf_expandC_isSome`); Sail's `execute` on a compressed instruction is its `execute` on the base instruction, for every state (`sail_execute_expandC`), so the base row's term run on Sail's state (`sail_execute_C_isem`); and **`RV32_Arch_Model` equals Sail's `execute` on each**, in M2.4's form `ExecRel` (`exec_C`) | **proved** (M4: C). G1 for every machine and field value; `sail_execute_C_isem` and `exec_C` assume `Rel` and the base instruction's side condition (`exec_C`: `ExecSideT`, a C.LW, C.SW, C.LWSP or C.SWSP in RAM, at a device register, misaligned or faulting). No row is added to `semOf`, so no term and no generated function of `generated` changes (since G5a the compressed kinds also have terms of their own, read off Sail's `execute_C_*`, in a second dispatch `semOfC`; `semOf` is unchanged) | `ISemTerms_Compressed.lean`; `Sail_Bridge/ExecCmp.lean` |
| `RV32_Arch_Model` equals Sail's model on runs made of ClassI steps (below) | **proved** (M2.4), from a related state (`Rel`) with every RAM byte present. The theorems speak of Sail's own generated loop, `loop.while_0 n` (`n` iterations of the `while` body Sail emits), and Sail's `loop` itself starts with those iterations | `Sail_Bridge/Run.lean`: `arch_eq_sail_on_classI`, `sail_loop_on_classI` |
| `Fast_Engine` equals Sail's model on runs made of ClassI steps | **proved** (M2: the two above composed; since M2.5 an instance of the engine theorem below) | `Sail_Bridge/FastSail.lean`: `fast_eq_sail_on_classI` |
| Each engine runs `RV32_Arch_Model`'s driver loop (the engine contract). Seen through its view, `n` steps of the engine are `n` steps of `RV32_Arch_Model.driverStep`, with the same stop reason and the same steps left. Its counting run (`stats`) is the same run. Its loaded state is `RV32_Arch_Model.init` on the image's bytes | **proved** (M2.5) for both engines. `fast`: from M2.3's theorems; its loaded state has `Fast_Engine`'s invariant for every image (the loader proved, below). `arch`: no assumption (since 2026-12-22 its state is a page table and the machine, and its view reads the table first: `archStep_view`, from the fold below) | `LIFTRV32Sail/EngineSound.lean`: `fastEngine_sound`, `archEngine_sound`, `fastEngine_run_view`, `archEngine_run_view`, `fastEngine_load_inv_image`, `archView_load`, `archStep_view` |
| **The engine `arch` runs in time linear in a run's length**: after each step it reads the registers into an array (`compactX`), and folds the bytes of the step's store into a page table (4 KiB pages in a hash map), the machine it steps reading the table first and the program image below it; so no read walks back through more than one step's writes. The step with its bytes (since 2026-12-24): `arch` steps by `Arch_Engine.driverStepFP`, `RV32_Arch_Model.driverStep` written as three parts (`run_hart_active`, the rest of `try_step`, the rest of the driver step), whose first part also gives the bytes of the store of the instruction it decoded (`storeBytes`: none unless its base instruction is a store), so the instruction is fetched and decoded once a step; its step is the driver step, and it changes memory only at those bytes, for every machine and every step (the handlers, the clock and the CSR file write none; each instruction writes only its store's bytes). The fold: from a machine whose memory is the table's over the image, the table after the fold of the step's bytes holds the step's memory at every address | **proved**, kernel-only and Sail-free, for every machine, step and table (no invariant: a page of the wrong size is read again before it is written; the three parts are `try_step` and `driverStep` by definition, `rfl`). Not proved: the time bound itself (measured: the speed section) | `Arch_Engine/Step.lean`: `driverStepFP`, `runHartFP`, `storeBytes`; `Arch_Engine/Fold.lean`: `driverStepFP_fst`, `runHartFP_fst`, `try_step_eq`, `driverStep_eq`, `driverStepFP_frame`, `runHartFP_frame`, `notStored_storeBytes`, `fold_mem`, `overlay_setByte`, `overlay_setBytes_map`, `overlay_empty`, `ISem.semOf_frame`, `ISem.semOfC_frame`; `Fast_Arch_Proof/Frame.lean`: `execute_mem`, `try_step_stepped`, `handle_exception_mem`, `handle_interrupt_mem`, `tick_clock_mem`, `write_CSR_mem`; `EngineSound.lean`: `compactX_eq` |
| `lift_run engine:<name>` runs `RV32_Arch_Model`'s driver loop from the loaded image, whichever engine the selector returns. The start is `RV32_Arch_Model.init` on the image's memory (`imageMem`) | **proved**, with no assumption since the loader is proved (M2.5 assumed well-formed pages; `selectEngine_sound` and `selectEngine_run` keep that form) | `EngineSound.lean`: `selectEngine_loaded`, `selectEngine_run_image`, `archStart_image` |
| Every engine with the contract equals Sail's model on runs made of ClassI steps: stated once, with no proof about Sail per engine | **proved** (M2.5: the contract composed with M2.4); `fast` and `arch` are its instances (since 2026-12-22 `arch`'s on its state `ArchState`, through its view `archView`) | `Sail_Bridge/FastSail.lean`: `engine_eq_sail_on_classI`, `fastEngine_eq_sail_on_classI`, `archEngine_eq_sail_on_classI` |
| Two engines with the contract, loaded from the same image, end `n` steps in the same state | **proved** (M2.5, for any ISA) | `pass/ISA/Shared/LIFT/Engine.lean`: `IsaEngine.SoundWith.agree` |
| Every engine with the contract, seen one step at a time as a core engine (`Sim.Engine_Core`, the structure the RTL routes' engines map into too: one step is `run s 1`), has the core's contract against the reference's step (`R.runN 1`) and stops exactly where and why the reference stops; for route 1, every engine the selector returns, from every loaded image | **proved** (sim/ reorganization, Phase 6b, for any ISA), from the run contract at `n = 1` | `pass/ISA/Shared/LIFT/Engine_Core_Instance.lean`: `IsaEngine.SoundWith.toEngineCore`, `IsaEngine.SoundWith.halts_as`; `EngineSound.lean`: `selectEngine_core_sound` |
| Two engines with the core's contract and exact stops take the same step from states that view the same (the same output and view after it, or the same stop), and run alike from one start: what the lockstep harness checks at every step | **proved** (Phase 6b, for any engine, RTL or ISA) | `formal/lean/LeanSemanticPrimitives/Sim/Engine_Core.lean`: `Engine_Core.step_agree`, `Engine_Core.trace_agree_exact` |
| `RV32_Arch_Model`'s `execute`, on each of 46 instruction kinds (RV32I's base integer ones, ClassI below, and the 8 of M), is that kind's `ISem` term run on `RV32_Arch_Model`'s machine (`archRun`: the outcome as Sail's `ExecutionResult`, and the machine) | **proved** (G1), for every machine and every field value, with no assumption: the terms keep `RV32_Arch_Model`'s traps (a jump target with bit 1 set while `misa.C` is off, misaligned and faulting loads and stores), its device accesses (behind the interface) and division by zero. The terms and the proofs are made by a program (`isem_table`) that is not trusted; the kernel checks each proof | `LIFTRV32Sail/ISemTerms.lean`: `sem_<NAME>.eq`, `semOf.sound`, `execute_eq_isem`, `archTable_sound`; `LIFTRV32Sail/ISemIface.lean` (the interface, the helper lemmas); `pass/ISA/Shared/LIFT/ISemReify.lean` |
| Any `ISem` term, run on `RV32_Arch_Model`'s machine and on Sail's state (`sailIface`: Sail's own register, memory and CSR operations, its privilege, its CSR access check and MRET's return) from related states, gives the same outcome and related final states | **proved once, for every term** (G2), by induction on `Stmt` and `Expr` (the ISA-independent `Stmt.run_sim`) from M2.4's `Rel` lemmas, for a term that reads only `misa` and `mstatus` at a literal CSR number, writes none at a literal number, and whose loads and stores are `MemOK` (aligned, RAM, not a device) where `RV32_Arch_Model`'s run reaches them; since M4's CSR instructions also its CSR reads and writes at a computed number, each where `RV32_Arch_Model`'s access check passes (`AccessOK`), the privilege, the check and MRET's return (`Sail_Bridge/Csr.lean`, below); Sail's frame is unchanged | `Sail_Bridge/ISemSail.lean`: `sailSim`, `sail_sim`, `sail_sim_run`; `pass/ISA/Shared/LIFT/ISemSim.lean`: `Stmt.run_sim` |
| Sail's own `execute`, on each of the 46 kinds, is that kind's `ISem` term run on Sail's state (`sailRun`) | **proved** (G2), under `Rel` and the kind's side condition (`ExecSide`, M2.4's: an even jump or branch target, a `MemOK` load or store; nothing for the others). Sail's code can fail (a register missing from its map, an assertion) and reads registers the terms do not (Zicfilp, FIOM), so the equation needs `Rel`. The 46 proofs are made by a program (`isem_bridge` with Sail's configuration) that is not trusted; the kernel checks each, and the control (built with them) shows the program refuses ADD against SUB's term and LW against LH's | `Sail_Bridge/ISemSailTerms.lean`: `sail_semOf_sound`; `Sail_Bridge/ISemSailReify.lean` (the configuration, the rewriting lemmas); `pass/ISA/Shared/LIFT/ISemBridge.lean` |
| **`RV32_Arch_Model` equals Sail's `execute` on each of the 46 kinds, M included**: Sail returns `RV32_Arch_Model`'s result and a state related to `RV32_Arch_Model`'s new machine, frame unchanged (M2.4's `ExecRel`) | **proved** (G2): G1's theorem, the simulation and the per-kind theorem composed. Assumes `Rel` and `ExecSide`. New: the 8 kinds of M (MUL, MULH, MULHSU, MULHU, DIV, DIVU, REM, REMU), with no side condition; M2.4 covers only ClassI. ClassI again on this route (`exec_classI_isem`), except the RV64 shape `LOAD _ _ _ true 4` (LWU), which has no `ISem` row and is never decoded; M2.4's `exec_classI` is unchanged | `Sail_Bridge/ISemSailTerms.lean`: `exec_isem`, `exec_M`, `exec_classI_isem` |
| **`RV32_Arch_Model`, every engine with the contract and `lift_run` equal Sail's model on runs of ClassI and M steps** (`ClassIMRun`: each step as in ClassI, below, but the instruction is ClassI or one of the 8 kinds of M), from the step lemma to the end-to-end theorem from a program image | **proved** (M4, first slice). Each statement is its ClassI theorem's with `StepIM`/`ClassIMRun` for `StepI`/`ClassIRun`, under the same assumptions. On M the execute lemma is `exec_M` (G2), the side conditions (`ExecSide`, `MemSide`) are `True`, nothing is stored and the next pc is pc + 4 (`exec_M_nextPC`, `exec_M_htif`). The step and run theorems are proved once for any steps with `StepSound` (each step is `StepOK`: no pending interrupt, `FetchOK`, it retires, the execute lemma from every related state, `nextPC` even; and it leaves HTIF alone); ClassI and ClassI-and-M are its two instances, and every ClassI statement is unchanged. A ClassI run is a ClassI-and-M run (`ClassIRun.toClassIMRun`), and every M instruction the decoder makes is in the class (`decode_MUL_mKind`) | `Sail_Bridge/ClassIM.lean`: `try_step_eq_classIM`, `arch_try_step_classIM`, `arch_eq_sail_on_classIM`, `sail_loop_on_classIM`, `engine_eq_sail_on_classIM`, `fastEngine_eq_sail_on_classIM`, `archEngine_eq_sail_on_classIM`, `fast_eq_sail_on_classIM`, `engine_eq_sail_from_image_classIM`, `lift_eq_sail_from_image_classIM`; the generic forms in `Sail_Bridge/Step.lean` (`StepOK`, `try_step_of`), `Run.lean` (`StepSound`, `RunOf`, `arch_eq_sail_on_of`, `sail_loop_on_of`), `FastSail.lean` (`engine_eq_sail_on_of`), `EndToEnd.lean` (`lift_eq_sail_from_image_of`) |
| **`RV32_Arch_Model` equals Sail on a load or store that succeeds on a device** (`DevOK`: LW or SW, aligned, at a CLINT register, `msip`, `mtimecmp` and its high half, `mtime` and its high half, or at HTIF's `tohost` or `tohost + 4`), in M2.4's form `ExecRel`: a load returns the device's value; a store writes the device (`mip` through `clint_dispatch`, `mtimecmp`, `mtime`; HTIF's `tohost`, and the command a complete write runs: device 0 with payload bit 0 sets `done` and `exit_code = payload >> 1`, device 1 (the console) runs `reset_htif`) | **proved** (M4, device accesses), under `Rel` and `DevSide` (the access is `DevOK`), on G2's route: a wider memory predicate (`accOK`: `MemOK` or `DevOK`) for the simulation, whose memory fields are proved on the device paths from `Rel` (`sailSimAcc`), and the per-kind theorem for the loads and stores at a device, generated (`sail_semOf_sound_dev`, with a control that refuses LW against LH's term and SW against SH's). Sail's device code is proved equal to `RV32_Arch_Model`'s for every 4-byte data access in a device's region, faults included (`Rel.mem_read_mmio`, `Rel.mem_write_value_mmio`), by rewriting Sail's monad, never unfolding `bind`. `DevOK` is exactly an access that succeeds, against `RV32_Arch_Model`'s own code (`DevOK.read_ok`, `DevOK.write_ok`); every other device access faults. `Rel` and `Frame` are unchanged: a device write touches only registers `Rel` relates | `Sail_Bridge/Device.lean`: `Rel.clint_load`, `Rel.htif_load`, `Rel.clint_store`, `Rel.htif_store`, `Rel.mem_read_mmio`, `Rel.mem_write_value_mmio`, `Rel.vmem_read_dev`, `Rel.vmem_write_dev`, `DevOK`; `Sail_Bridge/ISemSailDev.lean`: `sailSimAcc`, `sail_sim_acc`, `sail_semOf_sound_dev`, `exec_isemD`, `exec_dev` |
| **End to end, from a program image to the program's real end**: a run of ClassI, M and device steps (`ClassIMDRun`, HTIF running) that ends with a step that sets HTIF's `done` (`ClassIMDEnd`), from the image: Sail's own `loop ()` after its start sequence returns, in a state `s'`; `lift_run engine:<name>`, given any fuel beyond the run, stops because HTIF signalled the end (`.done`) after the same steps; `s'` is related by `Rel` to `RV32_Arch_Model`'s machine after the last step, the engine's view is that machine after the driver's last step; Sail's `htif_done` and `htif_exit_code` and `minstret` are the engine's | **proved** (M4, device accesses). Assumes what `lift_eq_sail_from_image` assumes (even entry, Sail's whole RAM filled at the start, the fuel `n + 1 ≤ 2 ^ 62` for `loop`) and `ClassIMDEnd n` on `RV32_Arch_Model`'s run. The shape follows the code: Sail's loop does not tick the clock after HTIF's end (`loop.while_body_0`), while `RV32_Arch_Model.driverStep` (the engines') ticks on every second step, so on a last step that falls on a tick the engine's view is `tick_clock` of the related machine (only `mcycle`, `mtime`, `mip` differ; HTIF and `minstret` do not). The run theorems are proved once for steps that may write HTIF (`StepRun`: HTIF still running after each step; `StepSound`'s forms are its instances, statements unchanged), and once for the last step (`RunEnd.lean`) | `Sail_Bridge/ClassIMD.lean`: `lift_eq_sail_to_end_from_image_classIMD`, `lift_exit_eq_sail_to_end_classIMD`, `engine_eq_sail_to_end_classIMD`, `sail_loop_to_end_classIMD`, `arch_eq_sail_to_end_classIMD`, `try_step_eq_classIMD`, `arch_eq_sail_on_classIMD`; `Sail_Bridge/RunEnd.lean` (`…_to_end_run`, `loop_while_done`, `loopBody_end`); `Sail_Bridge/Run.lean` (`StepRun`) |
| **The trap path: Sail's entry into a synchronous exception is `RV32_Arch_Model`'s**, under `Rel`: `mcause` (the interrupt bit and the cause), `mepc`, `mtval`, `mstatus` (MPIE := MIE, MIE := 0, MPP := the privilege), the privilege (Machine), and the pc at the trap vector (`mtvec`, direct or vectored); everything else unchanged, frame kept | **proved** (M4, traps), once, for every privilege the trap is taken from, every cause and value, every pc (`Rel.exception_handler_trap`, what ECALL's `Trap` result will use), and `trap_handler` for interrupts too. Nothing is delegated: `medeleg` is 0 and S is off, so the delegatee is Machine (`Rel.exception_delegatee`). The models differ only on a reserved `mtvec` mode (`RV32_Arch_Model` jumps to 0, Sail stops with an internal error); `Rel` already excludes it (`Inv.mtvec`) and no step stores one (Sail's `legalize_tvec` keeps the old mode). Sail's callbacks look the five register names up in its CSR name map (a string match, checked by the kernel) and change nothing. After the trap `Inv` holds and the trap vector is even. Stepped by rewriting; no proof unfolds `bind` | `Sail_Bridge/Trap.lean`: `Rel.handle_exception`, `Rel.exception_handler_trap`, `Rel.trap_handler`, `Rel.exception_delegatee`, `tvec_addr_eq`, `handle_exception_nextPC_even` |
| **`RV32_Arch_Model` equals Sail on a load or store that traps**, in M2.4's form `ExecRel`: misaligned (`MisOK`: LH, LHU, LW, SH, SW at an address that is not a multiple of the width; `E_Load_Addr_Align`/`E_SAMO_Addr_Align` before any access) or faulting (`FaultOK`: aligned, at a device that refuses it, a width of 1 or 2 bytes or another offset than the seven registers of `DevOK`, or where there is no device and no memory; an access fault); nothing changes | **proved** (M4, traps), under `Rel` and the new side conditions next to `MemOK` and `DevOK`, on G2's route: the simulation with the faults (`sailSimT`, memory predicate `accOKT`: `MemOK`, `DevOK` or `FaultOK`; a misaligned access is never reached, the terms trap first) and the per-kind theorems, generated (`sail_semOf_sound_mis`, `sail_semOf_sound_fault`, with controls that refuse misaligned LW against LH's term and SW against SH's, faulting LW against LB's and SW against SB's). `FaultOK.read_err`, `FaultOK.write_err`: against `RV32_Arch_Model`'s own code, these accesses fault and change nothing. Sail's 4-byte device faults reuse the device lemmas (`Rel.mem_read_mmio`, `Rel.mem_write_value_mmio`); the 1- and 2-byte device accesses and the accesses to no device are new (`Rel.mem_read_mmio_narrow`, `Rel.mem_read_none`, ...) | `Sail_Bridge/Fault.lean`: `MisOK`, `FaultOK`, `Rel.vmem_read_mis`, `Rel.vmem_write_mis`, `Rel.vmem_read_fault`, `Rel.vmem_write_fault`; `Sail_Bridge/ISemSailTrap.lean`: `sailSimT`, `exec_isemT`, `exec_mis`, `exec_fault` |
| **A step whose instruction traps, and `RV32_Arch_Model`, every engine with the contract and `lift_run` equal to Sail's model on runs that may trap, to the program's end** (`ClassIMTRun`, `ClassIMTEnd`: each step a ClassI or M instruction whose load or store is `MemOK`, `DevOK`, `MisOK` or `FaultOK`, retiring or trapping) | **proved** (M4, traps). On a trapping step both `try_step`s run `handle_exception`, then `tick_pc`, and do not count `minstret` (`StepTrap`, `try_step_trap`). What the run theorems use of a step is now that `RV32_Arch_Model` and Sail agree on it (`StepAgree`), whatever its result, with the machine after the step `RV32_Arch_Model.try_step`'s (`stepNext`); a retiring `StepOK` step is one, a trapping step another. The run, engine and end-to-end theorems are proved once for that (`StepRunAny`, `StepEndAny`, `RunEndAny`: `…_any`); the `StepRun` forms are their instances, statements unchanged. A ClassI or M instruction retires or traps with a `Memory_Exception`, nothing else (`exec_result_classIM`). A device-class run from a related state is one of these (`ClassIMDRun.toClassIMTRun`, `ClassIMDEnd.toClassIMTEnd`). Same assumptions as `lift_eq_sail_to_end_from_image_classIMD` | `Sail_Bridge/ClassIMT.lean`: `lift_eq_sail_to_end_from_image_classIMT`, `lift_exit_eq_sail_to_end_classIMT`, `lift_eq_sail_from_image_classIMT`, `engine_eq_sail_to_end_classIMT`, `arch_eq_sail_on_classIMT`, `try_step_eq_classIMT`, `StepT.agree`; `Sail_Bridge/Trap.lean`: `StepTrap`, `try_step_trap`, `arch_try_step_trap`; the generic forms in `Sail_Bridge/Step.lean` (`stepNext`, `StepAgree`), `Run.lean` (`StepRunAny`), `FastSail.lean`, `EndToEnd.lean`, `RunEnd.lean` (`StepEndAny`, `RunEndAny`) |
| `RV32_Arch_Model`'s `execute`, on each of the 16 CSR and system kinds (CSRRW, CSRRS, CSRRC and their immediate forms; ECALL, EBREAK, MRET, SRET, WFI, FENCE.I, FENCE.TSO, FENCE.I and FENCE with reserved fields, ILLEGAL), is its `ISem` term run on `RV32_Arch_Model`'s machine | **proved** (M4, G1 widened), for every machine and every field value, with no assumption. `ISem` grew in place for them: the privilege (`Expr.priv`), the CSR access check (`Expr.csrOK`), a CSR read and write at a computed number (`Stmt.rdcsr`, which binds the value, `Stmt.wrcsr`), the return from a trap handler (`Stmt.xret`, which binds the pc), and the outcomes `illegal`, `wait`, `trapAt` (a trap with no value: ECALL's `Trap`). The 46 old terms and every old statement are unchanged (checked under `pp.all` and by structural hash). The reifier reads `RV32_Arch_Model` as before, with a configuration that names the privilege (a `match` on it becomes `ite`s on `Expr.priv`; the proof cases on it), the access check, the CSR read and write, and MRET's `exception_handler` | `LIFTRV32Sail/ISemTerms.lean`: `sem_CSRRW.eq`, …, `semOf.sound`; `ISemIface.lean`; `pass/ISA/Shared/LIFT/ISem.lean`, `ISemReify.lean` |
| **Sail's CSRs and MRET equal `RV32_Arch_Model`'s, under `Rel`**: Sail's access check (`check_CSR`: the privilege, a read-only CSR not written, the CSR accessible) for **every** CSR number; its reads on the 27 CSRs accessible here; its writes on the 16 writable ones, each with Sail's legalization (`legalize_misa`, which reads `nextPC`; `legalize_mstatus`; `legalize_mie`; `legalize_mip`; `legalize_tvec`; `legalize_mcountinhibit`; `legalize_xepc`); MRET's `exception_handler` | **proved** (M4). On the 60 numbers `is_CSR_accessible` names both compute the same (S, U, F, V, Smcntrpmf, Zkr off; `counter_enabled` reads `mcounteren` = 0, so the counters are Machine-only); off them both say `false` (Sail's is `pure false` whatever the state). `Inv` holds after every write and after MRET: `legalize_mstatus` makes MPP 0b11 and MPRV 0 (U and S off), `legalize_tvec` keeps a direct or vectored mode, MRET's new privilege is MPP's, 0b00 or 0b11 by `Inv` (never Sail's internal error on 0b10). Sail's CSR callbacks look the name up and change nothing. Stepped by rewriting; no proof unfolds `bind` | `Sail_Bridge/Csr.lean`: `Rel.checkCsr`, `Rel.isCsrAccessible`, `Rel.readCsr`, `Rel.writeCsr`, `Rel.legalizeMstatus`, `legalize_mstatus_mpp`, `legalize_tvec_mode`, `Rel.exception_handler_mret` |
| **`RV32_Arch_Model` equals Sail's `execute` on the CSR and system instructions**, in M2.4's form `ExecRel`: Sail returns `RV32_Arch_Model`'s result (retire; `Illegal_Instruction` for a CSR access the check refuses, MRET from User, SRET, WFI from User, ILLEGAL; `Trap` for ECALL; `Memory_Exception` for EBREAK; `Enter_Wait` for WFI from Machine) and a state related to `RV32_Arch_Model`'s machine after it, frame kept | **proved** (M4), under `Rel` alone (no side condition), on G2's route: G1's terms, the simulation (above), and Sail's `execute` on each kind equal to its term on Sail's state (`ISemSailSys.lean`: the bridge tactic, with a configuration that cases on the privilege where a branch reads it, and for MRET and the CSR instructions the equations above in its context) | `Sail_Bridge/ISemSailTerms.lean`: `exec_sys`, `sysKind`; `Sail_Bridge/ISemSailSys.lean`: `sail_sem_<NAME>` |
| **The CSR and system instructions as steps, and `RV32_Arch_Model`, every engine with the contract and `lift_run` equal to Sail's model on runs with them, to the program's end** (`ClassSRun`, `ClassSEnd`: each step a ClassI, M, CSR or system instruction (`classS`) whose load or store is `MemOK`, `DevOK`, `MisOK` or `FaultOK`) | **proved** (M4, CSR and system instructions). A CSR or system instruction's `execute` returns one of five results (`exec_result_isem`, from G1's terms), and each is a step both `try_step`s take alike (`StepAgree`): it retires (`StepOK`; `nextPC` stays even, `exec_sys_nextPC_even`: MRET's target is `align_pc mepc`); it is illegal (`StepIllegal`: `handle_exception` with the instruction's bits as `mtval`, then `tick_pc`, `minstret` not counted); it returns ECALL's `Trap` (`StepCtl`: `exception_handler` on the result's privilege, control and pc, then `set_next_pc` and `tick_pc`); it traps with EBREAK's `Memory_Exception` (`StepTrap`); or it waits (`StepWait`: WFI from Machine; `wait_is_nop`, so the hart does not wait and the step counts as retired). `Inv` after each step comes with `Rel` (the CSR writes and MRET keep it, above). Every run of the class with traps is one (`ClassIMTRun.toClassSRun`, `ClassIMTEnd.toClassSEnd`). Same assumptions as `lift_eq_sail_to_end_from_image_classIMT` | `Sail_Bridge/ClassS.lean`: `lift_eq_sail_to_end_from_image_classS`, `lift_exit_eq_sail_to_end_classS`, `lift_eq_sail_from_image_classS`, `engine_eq_sail_to_end_classS`, `arch_eq_sail_on_classS`, `try_step_eq_classS`, `StepS.agree`, `StepIllegal`, `try_step_illegal`, `StepCtl`, `try_step_ctl`, `StepWait`, `try_step_wait` |
| **A step that takes a pending interrupt, and a step whose fetch fails: `RV32_Arch_Model` and Sail take them alike** (`StepIntr`: `RV32_Arch_Model`'s `dispatchInterrupt` returns an interrupt; `StepFetchFault`: no pending interrupt, and the fetch fails (`FetchFault`): the pc has bit 1 set while C is off, or the half-word at the pc, or (after a 32-bit instruction's low half-word read from RAM) the one at pc + 2, is in a device's region or where there is no device and no memory) | **proved** (M4, interrupts and fetch faults), under `Rel`. Sail's `dispatchInterrupt` is `RV32_Arch_Model`'s for every result (`Rel.dispatchInterrupt`, M2.4: it reads `mip`, `mie`, `mideleg` (0), `mstatus.MIE` and the privilege), and an interrupt is always taken to Machine (`dispatchInterrupt_machine`: `mideleg` is 0). On an interrupt both `try_step`s run `handle_interrupt` (slice 2's `Rel.trap_handler` with the interrupt bit set: `mcause`, `mepc` the pc, `mtval` 0, `mstatus`, Machine mode, the trap vector, direct or vectored), then `tick_pc`, without fetching and without counting `minstret` (`try_step_intr`). On a fetch that fails, Sail's `fetch` returns `RV32_Arch_Model`'s error at `RV32_Arch_Model`'s address (`Rel.fetch_fault`: `E_Fetch_Addr_Align` at the pc, or `E_Fetch_Access_Fault` at the pc or pc + 2; the CLINT and HTIF answer only 4- and 8-byte accesses, so a 2-byte fetch there faults), and both run `handle_exception` with the address as `mtval`, then `tick_pc`, `minstret` not counted (`try_step_fetchFault`). Each is a step the run theorems can take (`StepAgree`). A fetch from the ROM is not one (below). `Inv` after the step comes with `Rel`. Stepped by rewriting; no proof unfolds `bind` | `Sail_Bridge/Interrupt.lean`: `Rel.dispatchInterrupt_some`, `Rel.handle_interrupt`, `arch_try_step_intr`, `try_step_intr`, `StepIntr.agree`; `Sail_Bridge/FetchFault.lean`: `FetchFault`, `FetchFaultAt`, `Rel.fetch_fault`, `Rel.mem_read_mmio_fetch`, `Rel.mem_read_none_fetch`, `arch_try_step_fetchFault`, `try_step_fetchFault`, `StepFetchFault.agree` |
| **Runs with interrupts and fetch faults: `RV32_Arch_Model`, every engine with the contract and `lift_run` equal to Sail's model, to the program's end** (`ClassSIRun`, `ClassSIEnd`: each step a ClassS step, a step that takes a pending interrupt, or a step whose fetch fails) | **proved** (M4, interrupts and fetch faults). The run, engine and end-to-end theorems are instances of the generic ones (`StepRunAny`, `StepEndAny`) for `StepSI` (`StepSI.agree` picks `StepS.agree`, `StepIntr.agree` or `StepFetchFault.agree`), with no change to the run. A step that takes an interrupt or whose fetch fails leaves HTIF alone, so with HTIF running it is a step of the run (`StepIntr.toStepSIR`, `StepFetchFault.toStepSIR`). Every ClassS run is one (`ClassSRun.toClassSIRun`, `ClassSEnd.toClassSIEnd`), so these contain the ClassS theorems. Same assumptions as `lift_eq_sail_to_end_from_image_classS` | `Sail_Bridge/ClassSI.lean`: `lift_eq_sail_to_end_from_image_classSI`, `lift_exit_eq_sail_to_end_classSI`, `lift_eq_sail_from_image_classSI`, `engine_eq_sail_to_end_classSI`, `arch_eq_sail_on_classSI`, `try_step_eq_classSI`, `StepSI.agree` |
| **A step that runs a compressed instruction is one `RV32_Arch_Model` and Sail take alike** (`StepC`: no pending interrupt; the parcel at the pc fetched from RAM, outside the devices (`FetchOKC`); C on; the base instruction's load or store in RAM, at a device register, misaligned or faulting): Sail's `fetch` returns the one parcel, its decoder `RV32_Arch_Model`'s instruction, `nextPC = pc + 2`, its `execute` `RV32_Arch_Model`'s (`exec_C`); and Sail's `try_step` ends in a state related to `RV32_Arch_Model.try_step`'s, frame kept, whatever the instruction does: retire (`nextPC` the next parcel or a jump or branch target), trap with a value (C.LW, C.SW, C.LWSP, C.SWSP misaligned or faulting, C.EBREAK; Sail's trap entry is `RV32_Arch_Model`'s) or be illegal (`C_ILLEGAL`, the parcel zero-extended as `mtval`) | **proved** (M4: C), under `Rel`; `exec_C_result`: a compressed instruction gives no other result. Not covered: a compressed parcel fetched while C is off (an illegal instruction without `execute`) | `Sail_Bridge/StepCmp.lean`: `try_step_eq_classC`, `StepC.agree`, `Rel.fetchC`, `run_hart_active_execC`, `try_step_C_of`, `try_step_trapC`, `try_step_illegalC` |
| **Runs with compressed instructions: `RV32_Arch_Model`, every engine with the contract and `lift_run` equal to Sail's model, to the program's end** (`ClassSICRun`, `ClassSICEnd`: each step a ClassSI step or a compressed step, `StepC`) | **proved** (M4: C). The run, engine and end-to-end theorems are instances of the generic ones for `StepSIC` (`StepSIC.agree`: `StepSI.agree` or `StepC.agree`), with no change to the run; every ClassSI run is one (`ClassSIRun.toClassSICRun`, `ClassSIEnd.toClassSICEnd`), so these contain the ClassSI theorems. Same assumptions as `lift_eq_sail_to_end_from_image_classSI` | `Sail_Bridge/ClassSIC.lean`: `lift_eq_sail_to_end_from_image_classSIC`, `lift_exit_eq_sail_to_end_classSIC`, `lift_eq_sail_from_image_classSIC`, `engine_eq_sail_to_end_classSIC`, `arch_eq_sail_on_classSIC`, `try_step_eq_classSIC`, `StepSIC.agree` |
| **No engine stops at a compressed instruction**: `RV32_Arch_Model`'s driver loop never stops `unsupported`, nor does any engine with the contract from a state with its invariant, nor `lift_run engine:<name>` from any image | **proved** (M4: C), from `RV32_Arch_Model.driverStep_isSome` and the engine contract | `EngineSound.lean`: `selectEngine_ne_unsupported`, `engine_ne_unsupported`, `fastEngine_ne_unsupported`, `generatedEngine_ne_unsupported`, `archRef_runN_ne_unsupported` |
| **The bridge on any platform** (M3b): `RV32_Arch_Model`'s machine holds the memory map (`Machine.plat`: Sail's six `plat_*` registers; `Platform.lift` by default, or any `Platform` value a user gives). `Rel` relates Sail's six registers to `a.plat`, and RAM is the platform's (`inRAM a.plat`); the frame's memory clause is RAM as Sail's own registers give it (`inRAMs s`), and the frame keeps those two registers. Every step, run, engine and end-to-end theorem holds with its statement unchanged, except where a statement names RAM or `within_phys_mem`/`within_clint` (now of `a.plat`); the LIFT start keeps `Platform.lift` | **proved** (M3b) | `Sail_Bridge/Rel.lean`: `Rel`, `Frame`, `Rel.inRAMs_iff`; `Sail_Bridge/Mem.lean`, `Device.lean`, `Fault.lean`, `FetchFault.lean` |
| **A compressed parcel with C off is a step `RV32_Arch_Model` and Sail take alike** (`StepCOff`: no pending interrupt, the parcel fetched from RAM outside the devices, C off, pc bit 1 clear): both return `Illegal_Instruction` with the parcel zero-extended (Sail's decoder gives `C_ILLEGAL` and does not run it) and enter the trap with it in `mtval`; runs mixing such steps with ClassSIC steps (`ClassSICCOffRun`) equal Sail's | **proved** (M3b) | `Sail_Bridge/ClassCOff.lean`: `StepCOff.agree`, `arch_eq_sail_on_classSICCOff`, `sail_loop_on_classSICCOff` |
| **Sail's start on a platform given by the caller**: `Sail_Oracle.startSeqOn p resetPc misa` (`sail_model_init`, `p`'s six memory-map registers, the reset pc, `init_model`, `misa` written; no HTIF, no `init_boot_requirements`), the start `RV32_Arch_Model.initOn p misa` describes; a core's repository proves its own start relation with it | **defined** (gated in `SailAudit.lean`); **tested** by `lift_lockstep image` (below) | `Sail_Oracle/Start.lean`: `startSeqOn` |
| **The facts about a step that a run invariant on another platform needs**: every 32-bit word decodes to a ClassS instruction, a load or store of width 1, 2 or 4 (`decode_classS`, `decode_width`); the words that decode to a CSR instruction or MRET (`decode_sysW`); without `tohost` no step writes HTIF (`try_step_htif_none`); an instruction that is not a CSR instruction or MRET keeps `misa` and `mie` (`execute_csr_base`), and with Zca off one that retires leaves a next pc that is a multiple of 4 (`execute_nextPC_base`); the step of a retiring 32-bit instruction (`arch_try_step_retire`, `driverStep_of_try`) | **proved** (M3b; standard axioms) | `Sail_Bridge/StepFacts.lean` |
| Sail's model against `RV32_Arch_Model` on raw images and a platform given on the command line: `lift_lockstep image <bin>... [base:] [plat:] [reset:] [misa:] [stop:trap]` starts Sail's model with `startSeqOn` and `RV32_Arch_Model` with `initOn`, and compares their states after every step (every field `diffs` compares, the store's bytes) | **tested** (full tier, `tests/lockstep_test.sh`: a program on a platform with RAM over the whole 32-bit space, 5 steps, and on the configuration's platform, 3 steps; a core's repository runs it on its own programs and platform) | `LIFTRV32Sail/Sail_Oracle/Lockstep.lean` (`image`) |
| The oracle's self-tests `timer`, `msip` and `vectored` (the timer and software interrupts through the CLINT, a vectored `mtvec`) run inside `ClassSIEnd`; `traps` runs inside `ClassSICEnd` since M4's C slice (at gp 12 it runs the all-zero word, whose low half-word is the compressed `C_ILLEGAL`, a `StepC` step); so does `compressed` (every RV32 compressed instruction, a self-test since M4's C slice) | **tested, not proved**: that a run is in the class is read from the programs' code (every instruction ClassI, M, a device load or store, a CSR or system instruction, fetched from RAM; the interrupts steps of their own), not checked by a program; the lockstep compares `RV32_Arch_Model` and Sail at every step of these self-tests. No self-test makes a fetch fail | `Sail_Oracle/Programs.lean`; `tests/lockstep_test.sh` (full tier) |
| **The `ISem` compiler, for every term**: the code `compileRun F t` gives, on any target `F` (an interface of machine words: `UInt32`/`UInt64` at widths up to 64, `BitVec` above), returns an outcome and a state only when the term run on the target's view gives that outcome and the view of that state | **proved** (G3), once for every term, by induction on `Expr` and `Stmt`, from one lemma per operator and kind and the target's interface lemmas (`FIface.Sound`); ISA-independent. Not compiled (the code is `none`, the caller runs the term another way): CSR reads at a computed number, CSR writes other than those at a literal number the target makes (`FIface.wrCsr`, with its interface lemma `FIface.Sound.wrCsr`; none by default, so the RV32 target compiles no CSR write, as before; RV64's loads use it for their TLB fill), the trap return, the privilege, the CSR access check, a CSR the target does not read. The same code in continuation style (`compileRunK F ρ t env c s k kf`: each branch ends in `k o s'`, or `kf ()` where an access declines, so no outcome or state is built where branches join) is the direct code with its continuations, once for every term, by induction on `Stmt`. The fields' forms (`FForm`: what the engine promises about each field's word, fixed when specializing): a field of form `sext` (sign-extended) is its own sign extension, so `sext 32` of it is the word; a field of form `shl v` (shifted up by `v`, zeros below) is the word shifted down, and its concatenation with `v` low bits is the word or-ed with them; the theorems take the promise as a hypothesis (`env.Holds fm`) and give the term the fields' values through their forms (`env.absF fm`). The operators have machine forms at 64 bits as at 32: within `UInt64` and between `UInt32` and `UInt64` (sign and zero extension, extraction, a bit test, a shift by a 6-bit amount), the 64-bit signed compare, arithmetic shift and high products (`W64`, the high products from the four products of the 32-bit halves), and a `sext` field's sign extension to 64 bits is the machine's 32-to-64-bit one; so RV64's generated functions compute on `UInt32` and `UInt64` only (a trap's value, an `Outcome` field, stays a `BitVec`), and RV32's generated functions are the same terms as before | `pass/ISA/Shared/LIFT/ISemCompile.lean`: `compileRun_sound` (`compileE_sound`, `compileS_sound`, the `WK.*_abs` operator lemmas, `WK.sextS_abs`, `WK.concatS_abs`, `REnv.absF_get`; the 64-bit helpers' `W64.*_eq`); `compileK_eq`, `compileRunK_eq` |
| The compiler's target on `Fast_Engine`'s state (`fastIface`: registers read by `rget`, a register write recorded as the state's one pending write, done by `rset` when the registers are read back or at the step's end (`CS.regs`), loads and stores of 1, 2, 4 bytes by `rd*`/`wr*` when they are plain RAM accesses, else declined; `misa`) does `archIface`'s operations on the view, under `Fast_Engine`'s invariant; so the code of any term, from an instruction's start, gives `archRun` of the term on `preExec` (the machine `RV32_Arch_Model`'s step runs `execute` on), in the form M2.3's `fast_retire` takes | **proved** (G3) | `Generated_Engine/IfaceSound.lean`: `fastIface_sound`, `compileRun_arch` |
| The 46 RV32I and M kinds as plain Lean functions on `Fast_Engine`'s machine words (`gen_NAME`: straight-line code, `rget`, `rd*`, `wr*`, `UInt32` operations; a register write handed over as the state's pending write), each equal to the compiler's code of the kind's term in continuation style (`gen_NAME.eq : gen_NAME f0 … m s k kf = compileRunK fastIface ρ fm sem_NAME (REnv.cons f0 …) m s k kf`, `fm` the term's fields' forms under `rvForm`: the I, S, B and J immediates `sext`, the U immediate `shl 12`, any other field `low`) | **proved** (G3), by `rfl`, checked by the kernel; the functions and proofs are generated by `isem_gen` (partial evaluation of the compiler on each closed term), not written by hand; the 16 CSR and system kinds are not compiled (`isem_gen` refuses them; control in `Generated_Engine/Funs.lean`) | `Generated_Engine/Funs.lean` (`pass/ISA/Shared/LIFT/ISemGen.lean`) |
| **The engine `generated` has the engine contract** (`Fast_Engine`'s state, guards and decoder, then the generated functions, else `Fast_Engine`'s slow path): its step is `RV32_Arch_Model`'s driver step on the view and keeps `Fast_Engine`'s invariant, its run is `RV32_Arch_Model`'s driver loop; so every theorem stated for the selected engine (`selectEngine_run_image`, `lift_eq_sail_from_image` and the end-to-end theorems of M4) holds for `lift_run engine:generated` | **proved** (G3): each arm from the compiler's theorem on `Fast_Engine`'s state, `semOf.sound` and M2.3's decoder facts and slow path; no instruction is proved by hand. Since the speed fixes, each arm passes its continuations to the generated function (the end of a retired step, else the slow path), proved to be the direct code's end of step (`genK_spec`); the generated C builds no state record in a branch (two allocations per step, the step's result, as `fast`). The immediates it passes are the decoder's (`immI`/`immS`/`immB`/`immJ`, and LUI's and AUIPC's `w &&& 0xFFFFF000`), proved to keep their forms (`immI_s` … `immJ_s`, `immU_z`) with their fields the instruction's (`immU_f`), so the generated code uses them as `fast` does, with no sign extension recomputed. Since speed fix 4, no arm writes a register itself: the generated function hands the write over (its register and value) and one join point of the step shared by the arms (`doneR`) does the step's one `rset`, as `fast`'s `r` does; proved through the same lemmas (`fastIface_sound` and `compileRun_arch` on the registers with the pending write, `genK_spec` on either end of a retired step), `generatedEngine_sound`'s statement unchanged. Tested against `arch` and `fast` (`engine_lockstep_test.sh`). Speed: indicative numbers on a development machine in `Generator/README.md`; the server's timing not yet | `Generated_Engine/Sound.lean`: `genStepF_spec`, `genK_spec`, `immI_s`, `immU_f`, `genStep_view`, `genLoop_eq`; `EngineSound.lean`: `generatedEngine_sound`, `selectEngine_sound` (a third case) |
| **The engine `cached` has the engine contract** (`Fast_Engine`'s state, guards, arms and slow path, with a decode cache: a step runs the instruction recorded for its pc, or fetches and decodes it as `Fast_Engine` does and records it; a store drops the entry of the word it writes, every slow step drops the whole cache; HTIF's `done` is tested only after a slow step): its run is `Fast_Engine.run` from every state with `Fast_Engine`'s invariant; so every theorem stated for the selected engine (`selectEngine_run_image`, `lift_eq_sail_from_image` and the end-to-end theorems of M4, the RTL link) holds for `lift_run engine:fast+cache` | **proved** (M5b; since G4 the cache dispatch's instance at the hand-written arms): M5b's simulation, stated once for every instruction code with the contract (G4, above): under `CacheOK` (every entry is the code's decoded instruction of the word now at its pc) one step of the cache dispatch is the code's step with the cache dropped (`stepC_sim`: both are `elim` of the code's direct result, the contract's `exec_result`), every fast step keeps `CacheOK` for its new pages (`stepC_ok`: a fill records the decoded word, `cacheOK_cset`; a store changes only its own word, `cacheOK_store`, from the contract's `store_ok`), the empty cache after a slow step has it; then the loop by induction (`loopC_eq`, the invariant kept by the contract's `step_spec`), so its run is the step dispatch's (`run_eq`), which for the hand code is `Fast_Engine.run` (`Step_Dispatch.run_hand`). A fast step leaves `k`, so `done`, unchanged, for every code (`Step_Dispatch.stepOf_next_k`) | `Cache_Dispatch/Sound.lean`: `stepC_sim`, `stepC_ok`, `cacheOK_store`, `loopC_eq`, `run_eq`; `EngineSound.lean`: `cacheDispatchEngine_sound`, `cachedEngine_sound`, `cachedEngine_run` |
| `fast+cache` (M5b's `cached`) against `arch` and `fast`: the self-tests and 20 random programs step by step (each step a run of one step: a fresh cache and its fill), whole runs of the self-tests and random programs by each path `lift_run` takes (the cache's hits, fills, invalidations and drops), and the self-modifying programs as whole runs (an instruction rewritten by SW, SH, SB, and by a SW from another page, after it ran; since M5c also by a SW in a loop; each checks its own result) | **tested** (quick tier, `tests/engine_lockstep_test.sh`); a build with the store invalidation removed fails the four self-modifying programs of M5b (checked once, not in the tier) | `engine_lockstep fast+cache arch selftest`, `fast+cache fast random`, `fast+cache arch runs`, `fast+cache fast runs`, `fast+cache arch smc` |
| `fast+cache` on riscv-tests: the table's verdict, steps and minstret, `engine:fast`'s slow-path count and commit log, the same as `fast` at every step | **tested** (full tier, `tests/engine_riscv_tests.sh`; rv32ui-p-fence_i rewrites its own code): the same as `fast` to the end on all 63 programs (first run 2026-12-06 on `0b9918f40`) | `tests/engine_riscv_tests.sh` |
| **The engine `generated+cache` has the engine contract** (G4: the cache dispatch over the generated arms: `cached`'s decode cache, invalidation and `done` test, each cached instruction run by its function generated from the `ISem` terms): its run is `generated`'s from every state with `Fast_Engine`'s invariant, so every theorem stated for the selected engine holds for it | **proved** (G4), by instantiation: the cache dispatch's contract at the generated arms' (`generatedContract`); no proof about the generated arms beyond the contract | `EngineSound.lean`: `generatedCacheEngine_sound`, `generatedCacheEngine_run`, `generatedCacheEngine_ne_unsupported` |
| `generated+cache` against `arch`, `fast` and `generated`: the self-tests, 20 random programs step by step (each step a run of one step: a fresh cache and its fill), whole runs of the self-tests and random programs by each path `lift_run` takes, and the 6 self-modifying programs | **tested** (quick tier, `tests/engine_lockstep_test.sh`) | `engine_lockstep generated+cache arch selftest`, `generated+cache fast random count:20`, `generated+cache arch runs count:5`, `generated+cache generated runs count:20`, `generated+cache arch smc` |
| `generated+cache` on riscv-tests: the table's verdict, steps and minstret, `engine:fast`'s slow-path count and commit log, the same as `fast` at every step | **tested** (full tier): the same as `fast` to the end on all 63 programs | `tests/engine_riscv_tests.sh` (`dispatch_leg`) |
| **The engine `block` has the engine contract** (`Fast_Engine`'s state with `cached`'s decode cache and step, and basic blocks over the cache: a run of blocks reads the cache's entries from a pc, goes on through branches not taken and into the target of a taken branch or jump, and ends at a word with no entry, an instruction whose own guard fails, a store to a word with an entry or the page's end; no guard per instruction, one interrupt and fuel budget and one counter update per run of blocks; then one step of `cached`): its run is `Cached_Engine.run` from every state, so `Fast_Engine.run` from every state with `Fast_Engine`'s invariant; so every theorem stated for the selected engine holds for `lift_run engine:fast+block` | **proved** (M5c; since G4 the block dispatch's instance at the hand-written arms: M5c's proof stated once for every instruction code with the contract, an instruction in a block being the cache's arm by the contract's `exec_result`): every entry of the cache is at a pc that passes `Fast_Engine`'s fetch guard (`FetchOK`, kept by every fast step of `cached`: `stepC_fok`); the counters of `s` steps at once are `s` updates of `Fast_Engine.fin` (`adv_succ`, with `mipT_mipT`: a later tick overrides an earlier one); the mtime bound, from `RV32_Arch_Model`'s rule (each step starts with `dispatchInterrupt`, `tick_clock` every second step sets `mip.MTI := mtimecmp ≤ mtime`): below `irqBudget` every step starts with `noIrq` true (`irq_adv`); an instruction in a block is `cached`'s arm (`execI_res`); a run of blocks that retires `i` instructions is `i` fast steps of `cached`'s loop (`execBlock_sim`, `enterBlock_sim`); the loop is `cached`'s (`loopB_eq`), so `run_eq_cache`, `run_eq` (with `Cached_Engine.run_eq`), `runStats_run`; the contract as the block dispatch's at the hand-written arms (`blockDispatchEngine_sound`, `blockEngine_sound`, `blockEngine_run_view`); `selectEngine_sound` covers it | `Block_Dispatch/Sound.lean`: `execBlock_sim`, `loopB_eq`, `run_eq_cache`; `Block_Engine/Sound.lean`: `run_eq_cache`, `run_eq`; `EngineSound.lean`: `blockDispatchEngine_sound`, `blockEngine_sound` |
| `fast+block` (M5c's `block`) against `arch`, `fast` and `fast+cache`: the self-tests and 20 random programs step by step (each step a run of one step: a budget of 0, so `cached`'s step), whole runs of the self-tests and random programs by each path `lift_run` takes (runs of blocks, chaining through branches and jumps, the interrupt budget: the timer self-test's interrupt arrives in a spin loop, stores), and six self-modifying programs as whole runs (two whose rewriting store runs inside a block: it rewrites the loop's first instruction, or the instruction right after it) | **tested** (quick tier, `tests/engine_lockstep_test.sh`); a build whose store in a block keeps the entry fails the two in-block programs, and a build whose interrupt budget is two steps too long fails the timer self-test against `arch` (each checked once, not in the tier) | `engine_lockstep fast+block arch selftest`, `fast+block fast random`, `fast+block arch runs`, `fast+block fast runs`, `fast+block fast+cache runs`, `fast+block arch smc` |
| `fast+block` on riscv-tests: the table's verdict, steps and minstret, `engine:fast`'s slow-path count and commit log, the same as `fast` at every step | **tested** (full tier, `tests/engine_riscv_tests.sh`; the whole run `lift_run engine:block stats` reaches the blocks; the commit log and the lockstep run one step at a time, so `cached`'s step): the same as `fast` to the end on all 63 programs (first run 2026-12-06 on `0b9918f40`) | `tests/engine_riscv_tests.sh` |
| **The engine `generated+block` has the engine contract** (G4: the block dispatch over the generated arms: `block`'s runs of blocks, budgets and counters, each instruction run by its function generated from the `ISem` terms; a branch hands the block its next pc, so a branch not taken continues the block through its jump path): its run is `generated+cache`'s from every state and `generated`'s from every state with `Fast_Engine`'s invariant, so every theorem stated for the selected engine holds for it | **proved** (G4), by instantiation: the block dispatch's contract at the generated arms' (`generatedContract`) | `EngineSound.lean`: `generatedBlockEngine_sound`, `generatedBlockEngine_run`, `generatedBlockEngine_ne_unsupported` |
| `generated+block` against `arch`, `fast`, `generated` and `generated+cache`: the self-tests, 20 random programs step by step (each step a run of one step: a budget of 0), whole runs of the self-tests and random programs by each path `lift_run` takes, and the 6 self-modifying programs | **tested** (quick tier, `tests/engine_lockstep_test.sh`) | `engine_lockstep generated+block arch selftest`, `generated+block fast random count:20`, `generated+block arch runs count:5`, `generated+block generated runs count:20`, `generated+block generated+cache runs count:20`, `generated+block arch smc` |
| `generated+block` on riscv-tests: the table's verdict, steps and minstret, `engine:fast`'s slow-path count and commit log, the same as `fast` at every step (the commit log and the lockstep run one step at a time, so `generated+cache`'s step) | **tested** (full tier): the same as `fast` to the end on all 63 programs | `tests/engine_riscv_tests.sh` (`dispatch_leg`) |
| The knob words: `cache` selects `fast+cache`, `block` `fast+block`, and a later knob word overrides an earlier one (`generated+cache+block` is `generated+block`); each prints its canonical name. The selector's theorems cover every spelling, since they speak of whatever `selectEngine` returns. The removed aliases `gen` and `cached` are unknown engines (exit 2, the engines named) | **proved** (the selector's theorems) and **tested** (quick tier, `tests/engine_lockstep_test.sh`: `engine_lockstep cache arch selftest`, `block`, `generated+cache+block fast+step selftest`, and `lift_run`/`engine_lockstep` refusing `nope`, `cached` and `gen`; `Engine.lean`'s `#guard`s on `canonicalEngineName` and `selectEngine`, `Engine_Knobs.lean`'s on `Knobs.parse`) | `Engine.lean`: `selectEngine`, `canonicalEngineName`, `knobEngine`; `EngineSound.lean`: `knobEngine_sound`, `selectEngine_sound` |
| **Checkpoints restore what they saved** (`lift-ckpt v1`, M6): the six knob engines share `Fast_Engine`'s state, and their `save?` and `restore?` are `Fast_Engine.Ckpt.save` and `restore` (the format: `pass/ISA/formats/isa_engine.md` §6); for every state with `Fast_Engine`'s invariant, `restore (save m) = .ok m`, the exact state, so the engine contract's `ckpt` field holds for each knob engine and a checkpoint saved by one engine resumes on any other as the saved run would go on. `arch` has no checkpoints | **proved** (M6): each field's bytes give it back (`decN_encN`, `dec32_enc32`, `decK_encK`, `decHtif_encHtif`); the written pages, set at their indices into the empty pages, give the pages back since every other page is empty (`PagesOK`: `foldl_written`, `decPages_encPages`); the HTIF window's bounds, not stored, are the invariant's `hb`. Not proved: the file's reading and writing, and what `restore` gives for bytes `save` did not write (it checks the register count, x0, every range and the end, but that its result has the invariant is not proved) | `Fast_Arch_Proof/Ckpt.lean`: `restore_save`, `decode_encode`; `EngineSound.lean`: `ckpt_fast_state` |
| Checkpoints across engines: each self-test and 5 random programs cut after 1, half and all but one of their steps, saved by one engine, restored and run on by another, end as the whole run; saved again, the same bytes; one byte short, refused; on riscv-tests, `lift_run engine:fast+block max:<half> ckpt-out:` then `engine:generated ckpt-in:` gives the table's verdict, steps and minstret | **tested** (quick tier, `tests/engine_lockstep_test.sh`: `engine_lockstep fast+block generated ckpt`, `generated+cache fast ckpt`, `arch fast ckpt` refused; full tier, `tests/engine_riscv_tests.sh`) | `engine_lockstep <A> <B> ckpt`; `lift_run ckpt-in:`, `ckpt-out:` |
| **G4: one contract for every instruction code.** What a dispatch needs from the code that runs a decoded instruction, stated once (`Contract`): its arms in continuation style are their direct form's `elim` (so the step's, the cache's and the block's arms run the same instruction), `miss` comes only from the unknown instruction, a store changes only its own word and keeps the pages well formed, and the code's step (`Fast_Engine`'s guards, fetch, the code's decoder and arms, `Fast_Engine`'s end of a step and slow path) is `RV32_Arch_Model`'s driver step on the view and keeps `Fast_Engine`'s invariant. Met by the hand-written arms (their step is `Fast_Engine.stepF`, by `rfl`) and by the generated arms (their step is `Generated_Engine.genStepF`, arm by arm; no change to `isem_gen`'s output). The step dispatch (fetch and decode every step) over any code with the contract runs `RV32_Arch_Model`'s driver loop; its loop is `Fast_Engine.loop` for the hand code and `Generated_Engine.genLoop` for the generated code | **proved** (G4) | `Instruction_Code/Contract.lean`: `Contract`; `Instruction_Code/Hand_Arms_Sound.lean`: `handContract`, `stepOf_hand`; `Instruction_Code/Generated_Arms_Sound.lean`: `generatedContract`, `stepOf_generated`; `Step_Dispatch/Sound.lean`: `step_view`, `loop_eq`, `stepOf_next_k`, `loop_hand`, `loop_generated` |
| `generated` against `arch` and `fast` at every step: the self-tests, 20 random programs, whole runs by each path `lift_run` takes | **tested** (quick tier, `tests/engine_lockstep_test.sh`) | `engine_lockstep generated arch selftest`, `generated fast random`, `generated arch runs` |
| `generated`'s register write in one place (speed fix 4): the out-of-line calls of `lean_array_uset` in `generated`'s loop fall from 43 to 9 (`fast`'s: 11), none on an arm that writes a register (the one write, in `doneR`, is inlined by clang); per kind, `generated`/`fast` lui 0.95 -> 0.99, divu 0.78 -> 0.99, mul 0.94 -> 1.01; M0's four workloads, `generated` 4 to 7% faster, `fast` unchanged (its C is byte for byte the same) | **tested** on a development machine, indicative (objdump of the `-O2` build, no flag added; the per-kind benchmark and M0's workloads, `Generator/README.md`); the server's timing **not yet** | `Generated_Engine/Step.lean` (`doneR`, `retK`), `Generated_Engine/Iface.lean` (`CS.regs`) |
| G4's cache and block dispatches with an end of a step in each arm again (speed recovery): `Cache_Dispatch.stepC` passes `next` and `jump` as `finNext` and `finJump`, `Block_Dispatch.execI` passes `next`, `jumpWrite` and `store` as `nextEnd`, `jumpWriteEnd` and `storeEndAt`, partial applications of `@[inline]` functions that the compiler expands in each arm (as M5b's and M5c's arms had them), where G4's lambdas became one shared join point per kind of end; no closure, the same constructor sites; no statement and no proof changed (the proofs unify the helpers with the lambdas they stand for); M0's four workloads: `fast+cache` 1.02 to 1.10 times M5b's engine (at G4 0.96 to 1.05), `fast+block` 0.98 to 1.02 times M5c's (at G4 0.95 to 1.00), `generated+cache` 0.99 to 1.04 and `generated+block` 0.99 to 1.02 times G4's, `fast` and `generated` unchanged | **tested** on a development machine, indicative (the C read per loop, x86 instructions per step by a ptrace counter, M0's workloads; the speed section below); the server's timing **not yet** | `Cache_Dispatch/Step.lean` (`stepC`, `finNext`, `finJump`), `Block_Dispatch/Step.lean` (`execI`, `nextEnd`, `jumpWriteEnd`, `storeEndAt`) |
| **G4's speed passes keep every theorem.** The compiled code reads a half-word or a word with one bound check and the page borrowed (`rd16F`, `rd32F`: no reference-count change at a fetch of the step dispatch, a miss of the decode cache or a load), writes one with one bound check (`wr16F`, `wr32F`), runs the cache dispatch's step with the cache entry read where the code's arm matches on it (`stepCF`), and keeps a run of blocks' budget as a target (`execBlockF`, per-block fuel: the slot `q` where the budget runs out, which an instruction does not change, and the end `lim` of the straight-line part, the earlier of the page array's end and `q` (`limAt`), computed at each block's entry and jump target; an instruction tests only `j < lim`, where `execBlock` tested `b = 0` and `j < e` and counted down. Since 2026-12-13 the loop carries `lim` and `q` in place of `execBlock`'s array end and budget, so no more values than `execBlock` (in the C code both block engines' runs of blocks take 9 parameters, as `execBlock`'s did); G4's first form carried the array's end, `lim` and the budget after the part, one value more). Each equals the function the proofs use, as a `@[csimp]` theorem, so the compiler uses it and no theorem statement changes | **proved** (kernel-only, gated: standard axioms) | `Fast_Engine/Mem.lean`: `rd16_eq_rd16F`, `rd32_eq_rd32F`, `wr16_eq_wr16F`, `wr32_eq_wr32F`; `Cache_Dispatch/Step.lean`: `stepC_eq_stepCF`; `Block_Dispatch/Step.lean`: `execBlockF_eq` (from every target and limit `TInv` allows: `limAt_tinv`, `budAt_tgt`, `budAt_succ`), `enterBlock_eq_enterBlockF` |
| The speed passes on M0's four workloads (the server, an idle core pair, 7 interleaved rounds, the binary before them in the same rounds): the four passes together are 0.93 to 1.36 times the binary before them (geometric mean 1.16; `fast` 1.30, `generated` 1.20, `fast+cache` 1.33, `generated+cache` 1.00, `fast+block` 1.06, `generated+block` 1.13) | **tested** (timing; the engines' lockstep and riscv-tests legs on the new code) | `census/LIFT_speed.tsv` (2026-12-12) |
| **The register file's size is in its type** (2026-12-12): `Fast_Engine`'s registers are `Regs := Vector UInt32 33` and a register number is a `Reg`, a `UInt32` with its bound (below 32), which the decoder makes from the word's 5-bit fields (`rdR`, `rs1R`, `rs2R`) and the generated code from its masked fields (`regIdx`). Every register read compiles to one `lean_array_uget` and every write to the x0 test and one `lean_array_uset`, with no bound check and no fallback (before: an `Array UInt32` and a test of the index against its size at every access). The machine state, the decoded instruction (`DI`) and every proof that reads or writes registers are restated on the new types; `Inv` lost its field `xsize` (the size is the type's) | **proved** (kernel-only, gated: standard axioms). The engines' contracts and every theorem built on them keep their statements (the step, run, engine and Sail theorems). Internal lemmas whose statements name a register number or the register file changed with the types (listed in the commit; `rset_eq` is now stated with `Vector.set`) | `Fast_Engine/State.lean`: `Reg`, `Regs`, `rget`, `rset`, `Reg.idx_lt`; `Fast_Engine/Decode.lean`: `rdR`, `rs1R`, `rs2R`; `Fast_Arch_Proof/Regs.lean`: `rget_eq`, `rset_eq`, `rset_toArray`, `rX_bits_view`, `wX_bits_view` |
| **The engines over the hand-written arms folded to the profile's `misa`** (2026-12-13; since 2026-12-13, `fast`, `fast+cache` and `fast+block` only): the decoder reads `misa.M` and the jump check `misa.C` from `K` at every step. Each of the three engines over the hand-written arms runs a loop compiled for the profile's `misa` (`profileMisa`, RV32IMC's reset value `0x40001104`, `rv32imc.misa`): its step reads `misa` from `kd := k.withMisa profileMisa`, which the compiler folds (`kd` is read only through its fields and never built), everything else from `k` (`Fast_Engine.stepFM`: `stepF` is it at `mi = k.misa`, by definition; `stepCFM`, `execBlockFM`: copies of the cache and block dispatches' compiled steps, equal to them at `mi = k.misa`; `execBlockFM` is specialized on `mi` as well as on the code since 2026-12-14, so the compiled run of blocks gets the literal and carries no `mi`). The loop is entered only when the state's `misa` is `profileMisa`, and after any slow step that leaves another `misa` (a fast step never changes `K`) it hands the state to the engine's own loop, so a program that writes `misa` runs on. Each engine's run equals its run with that test at the start, as a `@[csimp]` theorem, so the compiled engines run the folded loops and every engine theorem holds of them unchanged. The three engines over the generated arms keep their own loops: folded, they ran 0.98, 0.97 and 0.95 times their unfolded loops on M0's workloads (the timing below); `runCP` and `runBP` take the folded loop for the hand-written arms only (a `match` on the code, a literal in each engine), and `Generated_Engine.genRun` has no swap. The counting loops (`lift_run stats`) keep the general loop | **proved** (kernel-only, gated: standard axioms); no statement changed. In the C code the folded loops read no `misa` and allocate no `K`; `generated`'s loop is the C code of the binary before the fold | `Profile_Fold.lean`: `stepFM_eq`, `stepCFM_eq`, `execBlockFM_eq` (each step with `mi = k.misa` is the engine's), `stepFM_next_k` (a fast step keeps `K`, from the step's code alone), `loopFP_eq`, `loopCP_eq`, `loopBP_eq` (the folded loop is the engine's from `misa = profileMisa`), `run_eq_runFP`, `run_eq_runCP`, `run_eq_runBP` (`@[csimp]`), `init_misa` (the reset leaves `profileMisa`) |
| The two passes above on M0's four workloads (the server, an idle core pair, 10 interleaved rounds, the CI lock held, runs dropped by the timing tool's rule (re-kept on 2026-12-25 from the same runs: a run is dropped when its CPU was busy beyond the run's own share or its sibling 50% busy or more), each new binary also relinked in three module orders as the placement control): the register file's size in its type is 1.15 times the binary before it (geometric mean; `fast` 1.292 (placement spread 0.003), `generated` 1.323 (placement spread 0.003), `fast+cache` 1.113 (placement spread 0.007), `generated+cache` 1.079 (placement spread 0.005), `fast+block` 0.994 (placement spread 0.105), `generated+block` 1.114 (placement spread 0.033)); profile folding is 1.01 times the binary before it (`fast` 1.023 (placement spread 0.004), `generated` 0.979 (placement spread 0.002), `fast+cache` 1.172 (placement spread 0.004), `generated+cache` 0.965 (placement spread 0.021), `fast+block` 0.978 (placement spread 0.049), `generated+block` 0.947 (placement spread 0.033)); slower than its placement spread: `generated`, `generated+cache`, `generated+block` under profile folding; the two together `fast` 1.32, `generated` 1.30, `fast+cache` 1.30, `generated+cache` 1.04, `fast+block` 0.97, `generated+block` 1.05 times the binary before the two passes | **tested** (timing; the engines' lockstep and riscv-tests legs on each new binary) | `census/LIFT_speed.tsv` (2026-12-13) |
| The two passes of 2026-12-14 on M0's four workloads (2026-12-14; the server, an idle core pair, 7 interleaved rounds, the CI lock held, runs dropped by the timing tool's rule (re-kept on 2026-12-25 from the same runs; none is dropped), each new binary also relinked in three module orders as the placement control): misa folding on the engines over the hand-written arms only is 1.063 times the binary before it on `generated+block` (placement spread 0.029), and the same within the spread elsewhere (`fast` 1.000, `fast+cache` 0.998, `generated+cache` 1.004, `fast+block` 0.999; `generated` 1.024); per-block fuel as a target slot is 1.044 times the binary before it on `fast+block` and 0.986 on `generated+block`, both within the spread (0.051, 0.029), and 1.000 to 1.008 on the other engines; the fallback (`generated+block` on `execBlock`, per-block fuel in `fast+block` only) was 0.958 on `generated+block` (spread 0.100), so the target form landed for both block engines. The two together: `fast` 1.000, `generated` 1.024, `fast+cache` 0.998, `fast+block` 1.043, `generated+block` 1.048 times the binary before those two passes. A first form of the target took the limit as `(limOf …).1`, which the compiled code boxed at every jump (an allocation): `fast+block` 0.71 and `generated+block` 0.67; `limAt` (a `USize`) removed it | **tested** (timing; the engines' lockstep and riscv-tests legs on each new binary) | `census/LIFT_speed.tsv` (2026-12-14) |
| Register promotion (registers kept in machine registers inside a block) | **not done**: in an interpreter a register number is data, so registers can live in machine registers only in code compiled per block. Its nearest steps are done: the register file without its bound checks and profile folding (the two rows above) | — |
| A load or store to the ROM (0x1000, 4 KiB), or a fetch from it | **not covered**, and not true as the models stand: `RV32_Arch_Model` reads its total memory (0 where the image has no byte), Sail's memory fails on a byte never written (lean-sail's `readByte`, `OutOfMemoryRange`) and the oracle writes no ROM byte (`Sail_Oracle/Start.lean`); a scratch evaluation from the oracle's start gives `RV32_Arch_Model` 0 and Sail the error `4096 Out of Memory Range`. `Rel` relates RAM bytes only and `Frame` keeps every other byte, while both models let a store write the ROM; covering it would change `Rel` | — |
| The same on `C_UNSUPPORTED` (not a Sail constructor; no parcel decodes to it since M4's C slice) and the RV64 load shape LWU (never decoded) | **not covered**: `semOf` gives `none`; the 27 compressed kinds use their base instruction's row (above) | — |
| The compiled `ISem` terms (`Stmt.exec` as native code) agree with `RV32_Arch_Model` | **tested**: the 62 terms against `RV32_Arch_Model.execute` on 500 random machines each (a random privilege, Machine mostly; the CSR instructions on a CSR number `RV32_Arch_Model` names half the time), `semOf`'s dispatch, six wrong pairs caught; the proof step refuses a wrong term | `tests/isem_test.sh` (quick tier, `lift_isem`) |
| `RV32_Arch_Model` equals Sail on every other step (a compressed parcel fetched while C is off is proved since M3b, below; the compressed instructions with C on are proved since M4's C slice, M steps since M4's first slice, the device accesses that succeed since M4's device accesses, the loads and stores that trap, with the trap entry, since M4's traps, and the CSR and system instructions (CSR accesses, `ecall`, `ebreak`, `mret`, `wfi`, `fence.i`, illegal instructions), their `execute` and their steps, since M4's CSR slice, and a step that takes a pending interrupt and a step whose fetch fails, with runs of them, since M4's interrupts and fetch faults, above) | **tested, not proved** (lockstep against Sail at every step: self-tests, 100 random programs, 63 riscv-tests) | `tests/lockstep_test.sh`, `tests/lockstep_riscv_tests.sh` |
| Compressed (C) instructions are run, as Sail runs them: `RV32_Arch_Model` has Sail's RV32 C constructors, its compressed decoder (`ext_decode_compressed`, Sail's with Zca on; Sail's `run_hart_active` executes a parcel only when Zca is on, `RV32_Arch_Model`'s too), its `execute_C_*` (each a call of the base `execute_*`, `expandC` naming it) and the 16-bit step (`nextPC = pc + 2`); `fast` and `generated` run them through their slow path (`RV32_Arch_Model`'s step; no fast path for C yet); no engine stops at one any more | **proved** that `RV32_Arch_Model` never stops (`try_step_ne_unsupported`, `driverStep_isSome`: every parcel decodes to a compressed instruction, never to `C_UNSUPPORTED`), that a compressed instruction executes as its base instruction (`execute_expandC`, for every machine), and the slow path's frame with a compressed store (`footprint` and `NotStored` grew; `run_hart_active_mem`); **tested**: the self-test `compressed` (`Sail_Oracle/Programs.lean`: every RV32 C instruction, a 32-bit instruction at a 2-aligned pc, C.EBREAK and a reserved encoding trapped) on the engines against each other at every step (quick tier) and against Sail at every step (full tier, `lift_lockstep selftest`), and rv32uc-p-rvc and rv32mi-p-ma_fetch on every engine, against Sail and in the commit-log comparison (full tier). Before M4's C slice `RV32_Arch_Model` and `Fast_Engine` stopped `UNSUPPORTED` at the first compressed instruction other than the all-zero one | `RV32_Arch_Model/Decode.lean`, `RV32_Arch_Model/Exec.lean`, `Fast_Arch_Proof/Frame.lean` |
| The start: `RV32_Arch_Model.init` and Sail's start sequence give related states | **proved** for a Sail state whose registers are at their reset values (`RegsAtReset`) and whose RAM holds the image's memory at every byte; and so for the oracle's own start state with the whole RAM filled (`fill:2097152`, 2 GiB), for an image whose entry is even. What remains: the oracle fills 64 KiB by default (`fill:64`). Its start state is the same on every byte it has and lacks the others, so `Rel` does not hold there; that a run reading only bytes it has is the same run is **tested, not proved** (a read of another byte stops the oracle with an error). The lockstep compares the start at step 0 | `Sail_Bridge/Reset.lean`: `startSeq_rel`; `Sail_Bridge/OracleStart.lean`: `initRegs_atReset`, `initMem_ram`, `oracle_start_rel` |
| The loader builds well-formed pages, and their view is the image's memory | **proved** for every image: the pages are well formed (`PagesOK`), and their view is `imageMem img`, the last covering segment's byte at each address below 2^32 (0 where no segment covers it) | `Fast_Arch_Proof/Loader.lean`: `pagesOf_ok`, `viewMem_pagesOf` |
| **End to end, from a program image:** if `RV32_Arch_Model`'s run from the loaded start is ClassI for `n` steps, `lift_run`'s run (any engine with the contract, through the selector) and Sail's start sequence followed by its generated loop end in related states | **proved**. Assumes: the image's entry is even; `ClassIRun n` from the start (a predicate on `RV32_Arch_Model`'s run); Sail starts from the oracle's start state with the whole RAM filled; for Sail's `loop` itself, `n ≤ 2 ^ 62` (its fuel). The rest is the trust base (below). With M instructions too: `lift_eq_sail_from_image_classIM` (`ClassIMRun`, above); with device accesses, and to the program's end: `lift_eq_sail_to_end_from_image_classIMD` (above); with steps that trap: `lift_eq_sail_to_end_from_image_classIMT` (above); with the CSR and system instructions: `lift_eq_sail_to_end_from_image_classS`; with interrupts and fetch faults: `lift_eq_sail_to_end_from_image_classSI` (above) | `Sail_Bridge/EndToEnd.lean`: `lift_eq_sail_from_image`, `engine_eq_sail_from_image` |
| Sail's real `loop` (a `while`) is what the theorems speak of | **proved**. LiveHD's patch 0002 of Sail's Lean backend emits every `while` without a termination measure as a total loop with fuel, so there is no copy: `loop` is `loop.while_0` with fuel `2 ^ 62` from `(0, 0)` (`rfl`), and `n ≤ 2 ^ 62` iterations of `loop.while_0` are the start of `loop`'s run. What remains: the fuel. Sail's `while` has no bound, while the Lean `loop` stops after `2 ^ 62` iterations; no run comes near it. Tested too: on 63 riscv-tests, `loop` and `loop.while_0` give the step driver's verdict and `minstret` | `Sail_Bridge/Loop.lean`: `loop_eq`, `loop_while_add`, `loop_prefix`; `Sail_Bridge/Run.lean`: `sail_loop_on_classI`; `tests/sail_loop_test.sh` |
| `lift_run` itself: reading the ELF, finding `tohost`, the commit log, printing (the run it calls is proved, above) | **tested, not proved** | `sim/lift_run.lean` |
| The commit log on every engine (`IsaEngine.logRun`, stepping by `runStats s 1`), and the lockstep harness (route 1's instance of LiveHD's one harness, `Sim.lockstepLoop`; since Phase 6b) | **tested, not proved**: whole runs by each path (`run`, `runStats`, `logRun`) end the same and give the same commit log on both engines; `lift_run engine:arch` gives `engine:fast`'s commit log on 63 riscv-tests | `pass/ISA/Shared/LIFT/Engine.lean`, `LIFTRV32Sail/EngineLockstep.lean`, `tests/engine_lockstep_test.sh`, `tests/engine_riscv_tests.sh` |
| The compiled program does what the Lean definitions say (Lean's compiler, `clang`, the C runtime's arrays and `ByteArray`) | **trusted**; running the native binary in the tests checks it | — |
| Sail's Lean model means what the RISC-V spec means: Sail RISC-V itself, and Sail's Lean backend with LiveHD's two patches (`Sail/intake/patches/sail`: `assert`, and the `while` loops with fuel) | **trusted**; tested against Spike and Sail's C emulator (commit logs). The vendored model is what the patched Sail makes, byte for byte | `tests/fast_diff_test.sh`, `tests/oracle_riscv_tests.sh`, `Sail/intake/check_intake.sh` |
| The RTL link's composition, for any spec, design and executable model: a design that passes the refinement-map check against a spec (with the spec's own facts) and a run of an executable model that refines the same spec, from the same start and answered by one environment, show the same streams on every channel, stalls removed on both sides | **proved** (M3a; HDLProof, Mathlib-free, for verdicts of any route) | `pass/lean/tools/HDLProof/Check/RefMapExec.lean`: `refmap_compose_exec`, `refmap_compose_exec_any`, `refmap_compose_exec_ref` |
| **The RTL link, once for every spec, ISA reference (profile), engine with the contract, design and observation map**: an engine loaded from an image and a design that passes the refinement-map check against a spec certificate (`RefMapChecked`, with the spec's own facts, `SpecFactsChecked`) show the same streams on every channel, stalls removed, when the reference's run refines the same spec (`hP`), both start in the same spec state, and one environment answers both; when the design has shown as many events as the engine's run, the streams and every result read off them are equal | **proved** (M3a), with the design's check, the spec's facts and `hP` as hypotheses: the check is a SAT verdict per design (an F1 axiom outside LiveHD's gates), `hP` a proof per spec and profile. The model's side is about the reference only and holds for every engine by the contract | `pass/ISA/Shared/LIFT/RTL.lean`: `LIFT.fast_rtl_streams`, `fast_rtl_streams_any` (verdicts of any route), `fast_rtl_prefix`, `fast_rtl_result`, `IsaEngine.SoundWith.exec_eq`, `IsaRef.exec_refines` (`hP` from one obligation per step) |
| The same for `lift_run`'s engines: every engine the selector returns (`arch` and the six knob engines), the model's side stated on `RV32_Arch_Model`'s run from the image | **proved** (M3a; the spec, its map and the design quantified) | `LIFTRV32Sail/RTL_Link.lean`: `lift_rtl_streams` |
| The toy instance: a 4-bit counter spec exported by lhd, a toy model (an engine and its reference) whose refinement of it is proved by evaluating the certificate in the kernel; for every design that passes its check against it, with a map that starts the count at 0, the model's stream and the design's agree | **proved** (M3a), with the two verdicts as hypotheses; a test fixture since 2026-12-13, gated by the test's own `RTLTheoremTestAudit.lean`, which `rtl_theorem_test.sh` builds (quick tier) | `pass/lean/tools/tests/fixtures/rtl_theorem_test/RTLTheoremTest.lean`: `LIFT.RTLTheoremTest.rtl_streams`, `ctr_refines`, `ctr_interp` |
| The toy design `ctrI` (counts when `go` is high, stalls otherwise) passes its check, its mutant `ctrM` (counts on a stall at 7) fails it (`comm c`), and `rtl_streams` applied to the two verdicts `sym_refmap` emits builds with only those verdicts as extra axioms; `ctrI`'s stream, computed on two stall patterns, is the counts in order | **tested** (quick tier, `rtl_theorem_test`; the verdicts are SAT/LRAT runs, not kernel proofs) | `pass/lean/tools/tests/rtl_theorem_test.sh`, `fixtures/rtl_theorem_test/` |
| A reference's own record of its run, and maps through spec refinements (M3b, generic): the record over `n` steps and induction over it; when each step's events present exactly the step's record, the run's events and streams as a spec run are the record's; a map of a reference's runs through a spec refinement is the run seen through it (`Exec.map`); through a one-to-one refinement, a run's events present the first spec's requests, mapped | **proved** (standard axioms) | `pass/ISA/Shared/LIFT/RTL.lean`: `IsaRef.trace`, `IsaRef.trace_induct`, `IsaRef.trace_map`, `IsaRef.exec_upTo`, `IsaRef.exec_annot`, `IsaRef.exec_stream`, `EventMap.map`, `IsaRef.exec_map`; `pass/lean/tools/HDLProof/Theory/Compose.lean`: `SpecRefines.OneToOne`, `OneToOne.annot` |
| **Progress: a design shows every event of LIFT's run** (M3b, generic): with `fast_rtl_streams`' hypotheses, justice of the design's environment requirements (a request held long enough is answered) and a rank on every channel of its map, for every step count there is a cycle at which, on every channel, the engine's stream is a prefix of the design's. The proof is Kahn's argument on the confluent spec (`Live.live`) and the checked rank obligations (`channel_progress`). No cycle bound: `helpful_bound` bounds the helpful cycles, but the environment's waits are not helpful | **proved** (standard axioms) | `pass/ISA/Shared/LIFT/RTLLive.lean`: `LIFT.Live.live`, `LIFT.Live.run_move_front`, `LIFT.fast_rtl_live_any`, `LIFT.fast_rtl_live` |
| **The commit level** (M3c, instance B, generic): a profile's commit spec `LIFT.Commit.spec P ow` (`pass/ISA/Shared/LIFT/Commit.lean`): one channel, three events per instruction (fetch: the pc, the order, mode, ixl and intr, takes the word; mem: the access and the registers read with their values, takes the load data; wb: the retirement, halt and the CSR reports), from the profile's semantics `Sem` (pc, mode, ixl, intr, registers read, access, retirement, CSR reports, next state), the order counted by the spec (`ow` bits); the record covers RVFI's fields, the CSR fields (`rvfi_csr_<name>_*`, 64 bits each) of the `nc` CSRs a profile reports among them (since 2026-12-24; `nc = 0` for a profile that reports none, whose words are the nine of before); the certificate's words read back are the words written (`ofInts_ints`, CSR words included); a reference with a count of its retirements (`View.cref`, its engine `View.cengine`) refines it from one obligation per step of the reference (`View.refines`), and its stream is the reference's commit records (`View.stream`; a record that does not read the count is the reference's own, `View.cref_trace`); the certificate's words (`Obs.ints`) and the memory hypothesis (`MemIf`, `envMem`: records answered by a memory obey its environment, `MemIf.obeysA_recs`, also on the certificate's words, `obeysA_encEnv`); through a certificate of the spec (a one-to-one `SpecRefines`), the run refines the certificate, presents the records' words and obeys the memory (`View.refinesC`, `View.streamC`, `View.obeysC`) | **proved**, kernel, standard axioms (`LIFT/Audit.lean`) | `pass/ISA/Shared/LIFT/Commit.lean` |
| The commit level exercised end to end (a profile, its certificate's proof, a core's check against it and `fast_rtl_streams` applied to the verdicts) | **not tested in LiveHD**: LiveHD's own tests no longer exercise it (the toy instance left LiveHD); a larger design will be added to the CI later. Today a core's own repository exercises it | `../../formats/commit_level.md` |
| A core at commit level | **not in LiveHD**: a core needs a profile at commit level (a `Sem`), its certificate's proof (certgen's translation validation and bit-vector model, then the agreement), its own observation map from its RVFI port and one check against the certificate; no new spec. These live in the core's repository | `../../formats/commit_level.md` |
| **The base of a certificate's bit-vector model** (M3c, generic): the lemmas certgen's generated proofs use (`LIFT/CertBV.lean`: `ag_run`, `ag_src`, `ag_pre`, one `bind_*` per operator form) | **proved**, kernel, standard axioms (`LIFT/CertBVAudit.lean`, lake: `tests/commit_cert_test.sh`); certgen's translation validation and bit-vector model on a whole certificate are not run in LiveHD (see the row above) | `pass/ISA/Shared/LIFT/CertBV.lean`, `pass/ISA/Shared/commit_cert/certgen.py` (`Circ.lean_model_files`) |

**Every `@[csimp]` swap in the route.** A `@[csimp]` theorem `f = g` makes the compiler run `g` wherever the
code says `f` (in every declaration compiled after the theorem: `Engine.lean` imports `Profile_Fold.lean`, so the
engines' code is compiled after those theorems), so the compiled code runs `g` while every theorem speaks of `f` and
keeps its statement. The
csimp gate (quick tier) checks that each such theorem has an `#audit_axioms` line (`Audit.lean`).

| the code and the proofs say | the compiled code runs | what `g` does differently | the theorem `f = g` |
|---|---|---|---|
| `rd16`, `rd32` (`Fast_Engine/Mem.lean`) | `rd16F`, `rd32F` | one bound check for the read's last byte, the page borrowed (G4) | `rd16_eq_rd16F`, `rd32_eq_rd32F` |
| `wr16`, `wr32` (`Fast_Engine/Mem.lean`) | `wr16F`, `wr32F` | one bound check for the write's last byte (G4) | `wr16_eq_wr16F`, `wr32_eq_wr32F` |
| `Cache_Dispatch.stepC` | `Cache_Dispatch.stepCF` | the cache entry read where the code's arm matches on it, so it stays borrowed (G4) | `stepC_eq_stepCF` |
| `Block_Dispatch.enterBlock` | `Block_Dispatch.enterBlockF` (with `execBlockF`) | a run of blocks keeps its budget as a target slot and computes each straight-line part's end at its entry, so an instruction tests only `j < lim` (G4; the target form with no extra loop value since 2026-12-14) | `enterBlock_eq_enterBlockF` (from `execBlockF_eq`) |
| `Fast_Engine.run` (`fast`) | `Profile_Fold.runFP` (with `loopFP`, `stepFM`) | the loop folded to the profile's `misa` while the state's `misa` is it | `run_eq_runFP` (from `loopFP_eq`) |
| `Cache_Dispatch.run` (`fast+cache`, `generated+cache`) | `Profile_Fold.runCP`: for the hand-written arms `loopCP .hand` (with `stepCFM`), for the generated arms `Cache_Dispatch.loopC .generated` | the same for `fast+cache`; `generated+cache` runs the dispatch's own loop | `run_eq_runCP` (from `loopCP_eq`) |
| `Block_Dispatch.run` (`fast+block`, `generated+block`) | `Profile_Fold.runBP`: for the hand-written arms `loopBP .hand` (with `enterBlockFM`, `execBlockFM`, `stepCFM`), for the generated arms `Block_Dispatch.loopB .generated` | the same for `fast+block`; `generated+block` runs the dispatch's own loop | `run_eq_runBP` (from `loopBP_eq`) |

**ClassI**, the class the proofs to Sail cover today. A step of `RV32_Arch_Model` is a ClassI step
(`Sail_Bridge/Step.lean`, `StepI`) when all of these hold:
- no interrupt is pending;
- the instruction is fetched from RAM, is 32 bits wide (not compressed), and the fetch does not fault;
- the instruction is one of the base integer ones: LUI, AUIPC, JAL, JALR, the six branches (BEQ,
  BNE, BLT, BGE, BLTU, BGEU), the loads LB, LH, LW, LBU, LHU, the stores SB, SH, SW, the immediate
  operations ADDI, SLTI, SLTIU, XORI, ORI, ANDI, the shifts SLLI, SRLI, SRAI, the register
  operations ADD, SUB, SLL, SLT, SLTU, XOR, SRL, SRA, OR, AND, and FENCE (`Sail_Bridge/Exec.lean`,
  `classI`);
- a load or store is aligned and goes to RAM, not to HTIF, the CLINT or the ROM;
- the instruction retires, so it does not trap.

`fast_eq_sail_on_classI` says nothing about a run with any other step. For example, riscv-tests'
start-up code (CSR writes, `mret`) is outside it. The M0 speed workloads are inside it, except
their final stores to `tohost`.

**ClassI and M** (`Sail_Bridge/ClassIM.lean`), the class of the `_classIM` theorems: a step is a ClassI
and M step (`StepIM`) when it is a ClassI step, except that the instruction may also be one of the 8
kinds of M: MUL, MULH, MULHSU, MULHU, DIV, DIVU, REM, REMU (`classIM`). An M instruction reads two
registers and writes one; it has no memory access and never traps, so the other conditions are
ClassI's. `ClassIMRun` asks it of every step of the run. Like ClassI, it says nothing about a run
with any other step: riscv-tests' rv32um tests start with the same CSR writes and `mret` as the
others.

**ClassI, M and devices** (`Sail_Bridge/ClassIMD.lean`), the class of the `_classIMD` theorems: a step is
a `StepD` step when it is a ClassI and M step, except that a load or store may also succeed on a
device (`MemSideD`: `MemOK`, or `DevOK`: LW or SW at a CLINT register or at HTIF's `tohost` or
`tohost + 4`). `ClassIMDRun` asks of every step of the run that it is a `StepD` step after which HTIF
has not signalled the end; `ClassIMDEnd n` asks that of the first `n` steps, and that the next one is
a `StepD` step that sets `done`: the program's end. The end of the oracle's self-test
(`Sail_Oracle/Main.lean`: `sw` of the command into `tohost`, then `sw` of zero into `tohost + 4`) has this
shape: the first store leaves `done` false (no complete command yet), the second completes the
command, device 0 with payload bit 0, and sets `done` (`RV32_Arch_Model.htif_store`). riscv-tests are outside the
class (CSR writes and `mret` at their start).

**ClassI, M, devices and traps** (`Sail_Bridge/ClassIMT.lean`), the class of the `_classIMT` theorems: a step
is a `StepT` step when it has no pending interrupt, a 32-bit instruction fetched from RAM, a ClassI or
M instruction, and its load or store is `MemOK`, `DevOK`, misaligned (`MisOK`) or faulting (`FaultOK`).
It may retire or trap: a trapping step enters the trap handler (`mcause`, `mepc`, `mtval`, `mstatus`,
Machine mode, the pc at `mtvec`'s vector) as Sail does. `ClassIMTRun` and `ClassIMTEnd n` ask that of
the run's steps as `ClassIMDRun` and `ClassIMDEnd` do; every `ClassIMDRun` from a related state is a
`ClassIMTRun`. Programs that take a trap usually run a handler written with CSR instructions and
return with `mret`, which are outside the class (they are in ClassS, below).

**ClassS: ClassI, M, devices, traps, and the CSR and system instructions** (`Sail_Bridge/ClassS.lean`), the
class of the `_classS` theorems: a step is a `StepS` step when it has no pending interrupt, a 32-bit
instruction fetched from RAM, a ClassI, M, CSR or system instruction (`classS`: also CSRRW, CSRRS, CSRRC
and their immediate forms, ECALL, EBREAK, MRET, SRET, WFI, FENCE.I, FENCE.TSO, the reserved fences, and
ILLEGAL, an encoding the decoder does not know), and its load or store is `MemOK`, `DevOK`, misaligned or
faulting. It may retire; trap with a value (a load or store, EBREAK) or with none (ECALL), entering the
trap handler as Sail does; be illegal (a CSR access the check refuses: a CSR absent here, a write to a
read-only one, too low a privilege; MRET from User; SRET; WFI from User), entering the trap with the
instruction's bits in `mtval`; or wait (WFI from Machine, counted as retired: the platform's
`wfi_is_nop`). `ClassSRun` and `ClassSEnd n` ask that of the run's steps as `ClassIMTRun` and
`ClassIMTEnd` do; every `ClassIMTRun` is a `ClassSRun`. The instructions of a program with its own trap
handler (CSR set-up, a trap, the handler's `csrr`, `mret`) and of riscv-tests' `p` environment (CSR
writes, `csrw` to CSRs absent here, which trap as illegal, `mret` to the test, `ecall` at its end) are
all in the class. That a given program's run is a `ClassSRun` (no pending interrupt at any step, every
fetch from RAM, no compressed instruction) is a fact about that run: the lockstep tests check it, the
theorems take it as their hypothesis.

**ClassSI: ClassS, interrupts and fetch faults** (`Sail_Bridge/ClassSI.lean`), the class of the `_classSI` theorems: a
step is a `StepSI` step when it is a ClassS step, or it takes a pending interrupt (`StepIntr`: `RV32_Arch_Model`'s
`dispatchInterrupt` returns one: an interrupt pending and enabled in `mip` and `mie`, in Machine mode with
`mstatus.MIE` set or in User mode), or its fetch fails (`StepFetchFault`: no pending interrupt; the pc has bit 1
set while C is off, or the half-word at the pc, or at pc + 2 after a 32-bit instruction's low half-word from
RAM, is in a device's region or where there is no device and no memory). `ClassSIRun` and `ClassSIEnd n` ask
that of the run's steps as `ClassSRun` and `ClassSEnd` do; every `ClassSRun` is a `ClassSIRun`. Programs driven
by the timer or software interrupt are in the class: the oracle's self-tests `timer`, `msip` and `vectored` set
`mtimecmp` or `msip` through the CLINT, enable the interrupt in `mie` and `mstatus`, spin until the handler has
run, and the handler reads `mcause` and returns with `mret`. `traps` is not: it runs the all-zero word, whose
low half-word is a compressed instruction (`C_ILLEGAL`); it is in ClassSIC (below). A fetch from the ROM
remains outside.

**ClassSIC: ClassSI and the compressed instructions** (`Sail_Bridge/ClassSIC.lean`), the class of the `_classSIC`
theorems (M4: C): a step is a `StepSIC` step when it is a ClassSI step or a compressed step (`StepC`, `Sail_Bridge/
StepCmp.lean`: no pending interrupt; the parcel at the pc fetched from RAM outside the devices, `isRVC`; C on;
the base instruction's load or store, if any, in RAM, at a device register, misaligned or faulting). Every
compressed instruction is covered: it retires, traps with a value or is illegal. `ClassSICRun` and
`ClassSICEnd n` ask that of the run's steps as `ClassSIRun` and `ClassSIEnd` do; every `ClassSIRun` is a
`ClassSICRun`. The oracle's `traps` self-test is in the class. A compressed parcel fetched while C is off
and a fetch from the ROM remain outside.

**Words used above.**
- *Pages:* `Fast_Engine`'s memory, 2^20 pages of 4 KiB, each a `ByteArray`. A page never written is empty
  and reads as 0.
- *Well-formed pages* (`PagesOK`): every page is empty or exactly 4,096 bytes long. The proofs read
  byte `k` of a page assuming that length.
- *The loader* (`pagesOf`): the function `lift_run` uses to write the ELF's segments into the pages,
  one byte at a time.
- *The image's memory* (`imageMem`, `Fast_Arch_Proof/Loader.lean`): the memory a program image describes, as
  `RV32_Arch_Model` sees it. At an address below 2^32 it is the byte of the last segment that covers the
  address (a segment's bytes past its file's bytes are 0), and 0 where no segment covers it. Every
  engine starts from `RV32_Arch_Model.init` on it (`archStart_image`).
- *Engine:* one of the route's simulators behind LIFT's one interface (`IsaEngine`,
  `pass/ISA/formats/isa_engine.md`): `fast` (`Fast_Engine`), `arch` (`RV32_Arch_Model` itself) and, since G3, `generated`
  (`Fast_Engine`'s decoder and the functions generated from the `ISem` terms). `lift_run engine:<name>`
  chooses one.
- *The engine contract* (`IsaEngine.SoundWith archRef Inv`): what each engine proves about itself,
  in M2.3's form `view (run s n) = Fast_Engine.archRunN n (view s)`. Every result about Sail comes from it
  through `RV32_Arch_Model`.
- *`Rel`:* `RV32_Arch_Model`'s state and Sail's state agree: x1..x31, the pc, the CSRs `RV32_Arch_Model` models, Sail's
  constant registers at this configuration's values, and every RAM byte (present in Sail's map and
  equal). Its invariants hold: not Supervisor mode, MPP is 00 or 11, MPRV is 0, the `mtvec` mode is
  0 or 1, the pc is even.
- *Every RAM byte present:* Sail's memory is a map that faults on a byte never written. The theorems
  need every RAM byte in the map, which is why the oracle writes zeros into RAM before loading.
  `fill:<KiB>` says how many (default 64); `fill:2097152` is the whole RAM, the oracle start state the
  start theorem speaks of (`ramKiB`).
- *Registers at their reset values* (`RegsAtReset`, `Sail_Bridge/Reset.lean`): before the start sequence,
  x1..x31 and the registers `RV32_Arch_Model` models that the sequence does not write hold 0 (or `false`), and
  `pmpcfg_n`, `vcsr`, `vtype` (read before written) hold their defaults. The oracle's `initRegs`,
  every register at its default, has it (`initRegs_atReset`).

## The three layers

| layer | what | form | state |
|---|---|---|---|
| Sail | Sail RISC-V's RV32IMC model, translated to Lean by Sail | executable Lean; hash-map state in a monad; about 58k instructions/s | done (M1, `Sail/`) |
| `RV32_Arch_Model` | the same ISA as a plain model, written for proofs | total functions over `BitVec`, one per Sail function; one `match` decoder | runs, the same as Sail at every step (M2.1, `LIFTRV32Sail/RV32_Arch_Model`); proved equal to Sail on ClassI, the base integer class (M2.4, `LIFTRV32Sail/Sail_Bridge`), and on ClassI with M, the device accesses and the loads and stores that trap (M4) |
| `Fast_Engine` | the simulator | machine words; registers in a `Vector UInt32 33` read at bounded register numbers (`Reg`), with no bound check; memory in `ByteArray` pages; the state passed as arguments of a tail-recursive loop; a fast path for the base-integer and M instructions that do not trap, `RV32_Arch_Model`'s own step for the rest | runs, the same as `RV32_Arch_Model` at every step (M2.2, `LIFTRV32Sail/Fast_Engine`, `lift_run`); proved equal in M2.3 |

Why not run Sail's model directly: its state is hash maps, its decoder tries 68 patterns in a row,
and every step goes through a monad. A probe of `Fast_Engine`'s shape ran about 2,500 to 3,500 times faster.

## The theorems

All kernel-only, with gate lines in `LIFTRV32Sail/Audit.lean` (or `SailAudit.lean` for those that
import the Sail model).

- **`Fast_Engine` refines `RV32_Arch_Model`** (a data refinement, through `Fast_Engine.view`; proved, milestone M2.3,
  `LIFTRV32Sail/Fast_Arch_Proof/ArchFast.lean`):
  ```lean
  theorem Fast_Engine.step_view (m : M) (h : Fast_Arch_Proof.Inv m) :
    (∀ m', step m = some m' → Fast_Arch_Proof.Inv m') ∧ (step m).map view = RV32_Arch_Model.driverStep (view m).1 (view m).2
  theorem Fast_Engine.runN_view (n : Nat) (m : M) (h : Fast_Arch_Proof.Inv m) :
    (view (runN n m).1, (runN n m).2) = archRunN n (view m)
  theorem Fast_Engine.loop_eq_runN (n : Nat) (m : M) :
    loop m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n = runN n m
  theorem Fast_Engine.run_init (entry tohost pages) (hp : PagesOK pages) (n : Nat) :
    (view (run (init entry tohost pages) n).1, (run (init entry tohost pages) n).2) =
      archRunN n (RV32_Arch_Model.init entry.toBitVec (tohost.map (·.toBitVec)) (viewMem pages), 0)
  theorem Fast_Engine.run_load (img tohost) (n : Nat) :        -- Fast_Arch_Proof/Loader.lean, no assumption
    (view (run (load img tohost) n).1, (run (load img tohost) n).2) =
      archRunN n (RV32_Arch_Model.init img.entry.toUInt32.toBitVec ((tohost.map (·.toUInt64)).map (·.toBitVec))
        (imageMem img), 0)
  ```
  - `view` is `RV32_Arch_Model`'s state (and the driver's tick count) of a `Fast_Engine` state; `Inv` says the register
    file's entry 0 is zero (its 33 entries are its type's, `Regs`), every page is empty or full, and the HTIF
    window's bounds are those of `tohost`.
  - `RV32_Arch_Model.driverStep` is `RV32_Arch_Model`'s step with the driver's clock: Sail's `try_step`, then `tick_clock`
    every second step. `archRunN` is the driver loop, which stops when HTIF is done.
  - `run_init` covers what `lift_run` runs: `Fast_Engine.run` from the start state is `RV32_Arch_Model`'s driver loop
    from `RV32_Arch_Model.init`. `run_load` is the same from a loaded image, with the loader proved
    (`Fast_Arch_Proof/Loader.lean`): `pagesOf_ok` gives `PagesOK`, and `viewMem_pagesOf` says the pages' view is
    `imageMem img`. Both are proved by folds: the loader is a fold of byte writes (`wr8`), each keeps
    the pages well formed and is a write on the view; a fold of writes over a segment's offsets is,
    at each address, the segment's byte or the byte before (`memWrites_range`); over the segments, the
    last covering segment wins (`segsWrite_apply`).
  - How it is proved:
    - the slow path once, for every case (`Fast_Arch_Proof/Slow.lean`): `view` undoes `ofArch`, given three
      facts about every `RV32_Arch_Model` step (`Fast_Arch_Proof/Frame.lean`): memory changes only at the bytes of the
      instruction's store, `nextPC` is `pc`, the tick count stays 0 or 1;
    - the fast path class by class (`Fast_Arch_Proof/FastPath.lean`): the decoder's path facts
      (`Fast_Arch_Proof/DecSpec.lean`), then for each instruction what `RV32_Arch_Model` computes on `BitVec` and `Int`
      equals what `Fast_Engine` computes on machine words (`Rtype`, `Itype`, `Branch`, `Load`, `Store`,
      `MulDiv`), and the end of the step (`minstret`, the clock tick) is `RV32_Arch_Model`'s (`Fast_Arch_Proof/Fin.lean`).
  - Bit-level facts are proved with `simp`, `omega` and `decide` on small domains (one bit position
    at a time), with no `bv_decide` and no native evaluation.
- **`RV32_Arch_Model` equals Sail**, through a relation `Rel` between `RV32_Arch_Model`'s machine and Sail's state (every
  RAM byte present; see "The bridge" below for what M2.4 proved). The plan's functional form was:
  ```lean
  theorem decode32_sail : encdec_backwards w (toSail a ρ ξ) = .ok (Instr.toSail (RV32_Arch_Model.decode32 (en a) w)) _
  theorem exec_<INSN> (hwf) : execute (<INSN> …) (toSail a ρ ξ) = .ok RETIRE_SUCCESS (toSail (RV32_Arch_Model.exec… a) ρ ξ)
  theorem fast_eq_sail : ∀ n ξ, ∃ ξ', loop.while_0 n (toSail (Fast_Engine.view m) ρ ξ)
                                    = .ok () (toSail (Fast_Engine.view (Fast_Engine.runN P sailTime n m)) ρ ξ')
  ```
  - The decoder lemma covers all 2^32 words. It splits Sail's chain of decode attempts into one lemma
    per alternative, then splits on the opcode and funct fields.
  - There is one lemma per instruction, about 60 in all. Each follows a template: M0's `exec_ADD`,
    with the register lemmas it shares, took 195 lines, 34 s to elaborate and under 2 s in the kernel.
  - Sail's top-level `loop` is a `while`. Lean's own `while` is partial, so the kernel cannot
    unfold it. LiveHD's patch of Sail's Lean backend emits it as a total loop with fuel,
    `loop.while_0`, and the proofs speak of that generated definition (no copy).
  - While the proofs grow, the result is stated per class of instructions (`fast_eq_sail_on C`),
    and `lift_run stats` reports the share of executed instructions that are in proved classes.
- **Time:** interrupts are taken only between instructions. The counters and the interrupt lines are
  inputs from a schedule, and `fast_eq_sail_sched` holds for every schedule.

## The bridge (M2.4): `RV32_Arch_Model` equals Sail on ClassI

`LIFTRV32Sail/Sail_Bridge`, built by lake (`lake build LIFTRV32Sail.Sail_Bridge.Audit`), kernel-only: no `sorry`,
no native evaluation, no `bv_decide`. The gate lines (`Audit.lean`) name only `propext`,
`Classical.choice` and `Quot.sound`.

**ClassI** is the base integer class: LUI, AUIPC, JAL, JALR, the six branches, LB/LH/LW/LBU/LHU,
SB/SH/SW, the immediate and register operations with the shifts, and FENCE.

**The relation** `Rel a s` (`Rel.lean`) between `RV32_Arch_Model`'s machine `a` and Sail's state `s`:
- x1..x31 are in Sail's map with `a`'s values (`xget`, the generated `Gen/Xregs.lean`);
- every other register `RV32_Arch_Model` models (`expect`) is in Sail's map with `a`'s value: the pc,
  `nextPC`, the privilege, the CSRs `RV32_Arch_Model` models, `minstret_increment`, the HTIF state; and the
  registers `RV32_Arch_Model` takes as constants (`medeleg`, `mideleg`, the counter enables, the envcfgs,
  `mseccfg`, `satp`, the Smcntrpmf configs, `elp`, the machine information CSRs, `hart_state`,
  the platform's memory map) hold the constant;
- every RAM byte, [0x80000000, 0x100000000), is in Sail's memory map with `a`'s byte;
- `RV32_Arch_Model`'s invariants (`Inv`): the privilege is not Supervisor, `mstatus.MPP` is 0b00 or 0b11,
  `mstatus.MPRV` is 0, `mtvec`'s mode is 0 or 1, the pc is even.

Every other Sail register, and every byte outside RAM, is a frame: `Frame s s'` says a step left
it unchanged, and every theorem below keeps it.

**The theorems:**

| theorem | statement | module |
|---|---|---|
| `Rel.rX_bits`, `wX_bits_eq`, `Rel.wX` | Sail's `rX_bits` is `RV32_Arch_Model`'s; `wX_bits` writes `setX`, and `Rel` holds with `RV32_Arch_Model.wX_bits` | `Rel`, `Instr`, `Gen/Xregs` |
| `Rel.readReg`, `Rel.setNextPC`, `Rel.tickPC`, `Rel.setMinstret`, ... | register reads under `Rel`; each register write of a step keeps `Rel` | `Rel` |
| `readBytes_eq`, `writeBytes_eq`, `sailWrite_get`, `arch_writeBytes` | lean-sail's byte reads and writes are `RV32_Arch_Model`'s | `Mem` |
| `Rel.within_phys_mem`, `Rel.within_clint`, `Rel.within_htif_*`, `Rel.within_mmio_*` | Sail's memory-map tests (on `Int`) are `RV32_Arch_Model`'s (on `Nat`) | `Mem` |
| `Rel.mem_read`, `Rel.mem_write_value`, `Rel.vmem_read`, `Rel.vmem_write` | an aligned access of 1, 2 or 4 bytes to RAM, outside the CLINT and HTIF, reads and writes `RV32_Arch_Model`'s bytes (the misaligned-split loop runs once) | `Mem` |
| `to_bits_truncate_eq` | Sail's `to_bits_truncate` is `BitVec.ofInt` | `Norm` |
| `ext_decode_eq` | for every word `w` with `w[1:0] = 0b11`: `ext_decode w s = .ok (Instr.toSail (RV32_Arch_Model.ext_decode a w)) s` | `Decode*` |
| `exec_classI` | for a ClassI instruction `i` with its side condition (`ExecSide`: a jump target is even; a load or store is `MemOK`): `execute (Instr.toSail i) s = .ok (resToSail (RV32_Arch_Model.execute a i).1) s'` with `Rel (RV32_Arch_Model.execute a i).2 s'` and `Frame s s'` | `Exec*` |
| `try_step_eq`, `arch_try_step` | on a ClassI step (`StepI`: no pending interrupt, a 32-bit fetch from RAM outside the devices, a ClassI instruction, `MemSide`, no trap), Sail's `try_step` and `RV32_Arch_Model.try_step` keep `Rel` (interrupt check, fetch, decoder, execute, `tick_pc`, `minstret`) | `Step`, `StepBase` |
| `loop_eq`, `loop_while_succ`, `loop_while_add`, `loop_prefix` | Sail's generated loop: `loop () = (loop.while_0 (2 ^ 62) (0, 0) >>= fun _ => pure ())` (`rfl`); one more unit of fuel is the condition, then `loop.while_body_0` and the rest; `n + m` iterations are `n`, then `m` (the condition only reads the state; `whileFuelM_add` for any such `whileFuelM`); for `n ≤ 2 ^ 62`, `loop ()` is `n` iterations of `loop.while_0` from `(0, 0)`, then the rest of its fuel | `Loop` |
| `Rel.tick_clock`, `loopBody_eq` | the driver's `tick_clock` every two steps; one iteration of Sail's loop, `loop.while_body_0 (i, k)` | `StepBase`, `Run` |
| `arch_eq_sail_on_classI` | if each of `RV32_Arch_Model`'s first `n` driver steps from `(a, i)` is ClassI (`ClassIRun`), `Rel a s` and HTIF has not ended: `archRunN n (a, i) = some (a', i')`, `loop.while_0 n (i, k) s = .ok (i', k) s'`, `Rel a' s'`, `Frame s s'` | `Run` |
| `sail_loop_on_classI` | the same for Sail's `loop` itself: if `n ≤ 2 ^ 62`, `Rel a s`, HTIF running and `ClassIRun n (a, 0)`, then `archRunN n (a, 0) = some (a', i')`, `Rel a' s'`, `Frame s s'` and `loop () s = (loop.while_0 (2 ^ 62 - n) (i', 0) >>= fun _ => pure ()) s'`: `loop` first runs those `n` steps | `Run` |
| `archRunN_agree` | on such a run, M2.3's `Fast_Engine.archRunN` (which stops early at HTIF's end or an unmodelled step) runs all `n` steps and ends where `archRunN` ends | `FastSail` |
| **`engine_eq_sail_on_classI`** (milestone M2.5) | for any engine `E` with the contract (`E.SoundWith archRef Inv`) and a state `m` with `Inv m`, `Rel (E.view m).1 s`, HTIF running and `ClassIRun n (E.view m)`: `loop.while_0 n ((E.view m).2, k) s = .ok ((E.view (E.run m n).1).2, k) s'`, `Rel (E.view (E.run m n).1).1 s'`, `Frame s s'`, and `E` ran all `n` steps | `FastSail` |
| `fastEngine_eq_sail_on_classI`, `archEngine_eq_sail_on_classI` | its instances for the engines `fast` and `arch` | `FastSail` |
| **`fast_eq_sail_on_classI`** (milestone M2) | for a `Fast_Engine` state `m` with its invariant, `Rel (view m).1 s`, HTIF running and `ClassIRun n (view m)`: `loop.while_0 n ((view m).2, k) s = .ok ((view (runN n m).1).2, k) s'`, `Rel (view (runN n m).1).1 s'`, `Frame s s'`, and `Fast_Engine` ran all `n` steps; since M2.5 the instance for `fast` restated (on `Fast_Engine.runN`, the run of `fast`) | `FastSail` |
| `sail_model_init_eq`, `config_is_valid_eq`, `reset_misa_eq`, `reset_pmp_eq` | Sail's start functions, one lemma each: the registers `sail_model_init` writes (`afterModelInit`); the configuration check passes; `misa` becomes 0x40001104 (RV32, I, M, C); the loop over the 64 PMP entries writes only `pmpcfg_n` (`intRange_loop`: Sail's integer-range loop keeps an invariant) | `Reset` |
| **`startSeq_rel`** (the start) | for every entry, `tohost`, memory `mem` and Sail state `s0` whose registers are at their reset values (`RegsAtReset s0`) and whose every RAM byte holds `mem`'s, with the entry even: `Sail_Oracle.startSeq entry tohost s0 = .ok () s1`, `Rel (RV32_Arch_Model.init entry tohost mem) s1`, and `s1.mem = s0.mem` | `Reset` |
| `initRegs_atReset`, `initMem_ram`, **`oracle_start_rel`** | the oracle's registers (`initRegs`) are at their reset values; with the whole RAM filled (`ramKiB` = 2,097,152 KiB), every RAM byte of the oracle's start memory holds `imageMem img`'s; so Sail's start sequence on `Sail_Oracle.startState img ramKiB` ends in a state related to `archStart img tohost`, every engine's start (entry even) | `OracleStart` |
| **`engine_eq_sail_from_image`**, **`lift_eq_sail_from_image`** (end to end) | for an engine with the contract whose loaded states have its invariant (or the engine `selectEngine name` returns), an image with an even entry, and `ClassIRun n (archStart img tohost)`: `(Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 n (0, 0)) (Sail_Oracle.startState img ramKiB) = .ok (i', 0) s'` with `Rel` between the engine's view after `n` steps (tick count `i'`) and `s'`; the engine ran all `n` steps; and for `n ≤ 2 ^ 62`, Sail's own `loop` after the start sequence passes through `s'` and goes on with the rest of its fuel | `EndToEnd` |
| `try_step_of`, `arch_try_step_of`; `arch_eq_sail_on_of`, `sail_loop_on_of`, `archRunN_agree_of`, `engine_eq_sail_on_of`, `engine_eq_sail_from_image_of`, `lift_eq_sail_from_image_of` | the step and run theorems once for any steps: the step lemma for a step with `StepOK` (no pending interrupt, `FetchOK`, it retires, Sail's `execute` on its instruction is `RV32_Arch_Model`'s from every related state, `nextPC` stays even); the run theorems for a predicate `P` on `RV32_Arch_Model`'s machines with `StepSound P` (each `P` step is `StepOK` and leaves HTIF alone), on the runs `RunOf P`. The ClassI theorems above are their instances (`StepI.toStepOK`, `stepI_sound`, `ClassIRun.runOf`), with their statements unchanged | `Step`, `Run`, `FastSail`, `EndToEnd` |
| **`try_step_eq_classIM`**, `arch_try_step_classIM`, **`arch_eq_sail_on_classIM`**, `sail_loop_on_classIM`, **`engine_eq_sail_on_classIM`**, `fastEngine_…`, `archEngine_…`, `fast_eq_sail_on_classIM`, **`engine_eq_sail_from_image_classIM`**, **`lift_eq_sail_from_image_classIM`** (M4: M in the step and run) | the ClassI theorems' statements with `StepIM`/`ClassIMRun` (the instruction ClassI or M) for `StepI`/`ClassIRun`: the generic theorems' instances for `stepIM_sound`; the execute lemma is `exec_classIM` (`exec_classI`, or G2's `exec_M`) | `ClassIM` |
| `Rel.clint_load`, `Rel.htif_load`, `Rel.mmio_read`, **`Rel.mem_read_mmio`**; `Rel.clint_store`, `Rel.htif_store`, `Rel.mmio_write`, **`Rel.mem_write_value_mmio`**; `Rel.setHtif` | Sail's device code is `RV32_Arch_Model`'s for every 4-byte data access in a device's region (CLINT or HTIF's window), faults included: a read gives `RV32_Arch_Model.mmio_read`'s result, state unchanged; a write gives `RV32_Arch_Model.mmio_write`'s result and a state related to its machine, frame kept (HTIF's command, `done`, `exit_code` and the console's `reset_htif` included) | `Device` |
| `vmem_read_of_mem_read`, `vmem_write_of_mem_write_value`; `DevOK`, `DevOK.read_ok`, `DevOK.write_ok`, **`Rel.vmem_read_dev`**, **`Rel.vmem_write_dev`** | an aligned 4-byte `vmem_read`/`vmem_write` is its one physical access; an access that succeeds on a device (`DevOK`) gives the device's value, or Sail's own state after the write | `Device` |
| **`sailSimAcc`**, `sail_sim_acc`, **`sail_semOf_sound_dev`**, **`exec_isemD`**, **`exec_dev`** | G2's simulation with the wider memory predicate `accOK` (`MemOK` or `DevOK`); Sail's `execute` at a device is the term run on Sail (generated, with a control); `ExecRel` under `ExecSideD` (`ExecSide` or `DevSide`) | `ISemSailDev` |
| `StepRun`, `StepSound.run`, `arch_eq_sail_on_run`, `sail_loop_on_run`, `archRunN_agree_run`, `engine_eq_sail_on_run`, `engine_eq_sail_from_image_run`, `lift_eq_sail_from_image_run` | the run theorems once for steps that may write HTIF: each `P` step is `StepOK` and HTIF has not signalled the end after it. The `StepSound` forms (`…_of`) are their instances, statements unchanged | `Run`, `FastSail`, `EndToEnd` |
| `loop_while_done`, `loopBody_end`, **`arch_eq_sail_to_end_run`**, `sail_loop_to_end_run`, **`engine_eq_sail_to_end_run`**, `engine_eq_sail_to_end_from_image_run`, **`lift_eq_sail_to_end_from_image_run`**, `lift_exit_eq_sail_to_end_run` | runs to the program's end (`RunEnd P Q n`: `n` steps of `P`, then a `Q` step that sets `done`): Sail's loop stops there without a clock tick, every engine stops with `.done` for any fuel beyond the run, its view the related machine after the driver's last step; Sail's `loop ()` returns; `lift_run`'s verdict (`.done`, exit code, `minstret`) is Sail's | `RunEnd` |
| **`try_step_eq_classIMD`**, `arch_try_step_classIMD`, **`arch_eq_sail_on_classIMD`**, `engine_eq_sail_on_classIMD`, `lift_eq_sail_from_image_classIMD`, **`arch_eq_sail_to_end_classIMD`**, `sail_loop_to_end_classIMD`, **`engine_eq_sail_to_end_classIMD`**, `engine_eq_sail_to_end_from_image_classIMD`, **`lift_eq_sail_to_end_from_image_classIMD`**, **`lift_exit_eq_sail_to_end_classIMD`** (M4: device accesses, the program's end) | the generic theorems' instances for ClassI, M and the device accesses (`StepD`; `StepDR` with HTIF running, `stepDR_run : StepRun StepDR`; `StepDE`, the step that sets `done`); the execute lemma is `exec_classIMD` (`exec_classIM`, or `exec_dev`); a decoded load is never LWU (`decode_loadOK`) | `ClassIMD` |

The decoder lemma covers all 2^30 words with low bits 0b11 (not only ClassI): it splits on the 32
opcodes and then on the fields each opcode's patterns compare, and evaluates both decoders on each
case.

**Not proved yet** (M4): Zicsr, ECALL, EBREAK, MRET, WFI, FENCE.I, FENCE.TSO and the reserved fences
in `execute` (M is proved: its `execute` since G2, through `ISem`, `exec_M`, "The bridge through
`ISem`" below; M steps in the step and run theorems since M4's first slice, `ClassIM.lean`; the
loads and stores that succeed on the CLINT or HTIF since M4's device accesses, `ClassIMD.lean`);
traps and interrupts in the step (a faulting device access included); compressed instructions;
fetches outside RAM. The relation covers them (it is the whole state), so each is new lemmas, not a
new relation. Not the ROM: `Rel` relates RAM bytes only, and Sail's memory has no ROM byte at the
oracle's start (see "What is proved, and what is not").

**Composition with `Fast ⊑ Arch`** (M2.3): `Fast_Engine.runN_view` rewrites `Fast_Engine.view (Fast_Engine.runN ...)`
into `RV32_Arch_Model`'s run; `arch_eq_sail_on_classI` takes `RV32_Arch_Model`'s run (`archRunN`, the iterate of
`RV32_Arch_Model.driverStep`) to Sail's. With `RV32_Arch_Model.runN` equal to `archRunN` (one `rfl` or one lemma, if
M2.3 defines it otherwise), `fast_eq_sail_on ClassI` is `rw [Fast_Engine.runN_view hInv]` followed by
`arch_eq_sail_on_classI n (Fast_Engine.view m) ...`.

**The start** (`Reset.lean`, `OracleStart.lean`). Sail's start sequence is concrete code on concrete
registers, so the proof steps through it, one statement at a time, with `simp` and lemmas that each
rewrite the first statement of an action applied to a state (`bind_writeReg`, a read lemma per
register, `bind_of` for a call with its own lemma). These lemmas are proved by rewriting, not by
`rfl`: with `bind` unfolded instead, the kernel checks each step by evaluating it, and for a chain of
register writes it computes hash-map inserts (a minute for 20 writes). Closed values (`misa`,
`mstatus`, the configuration's numbers) are checked by kernel evaluation of one small term each
(`decide +kernel`); no term holds the register map or the memory. The registers of `Rel` are then
looked up through the sequence's writes, one at a time.

**Cost** (lines; lake build time of each module on a loaded machine, load average 35 to 40, with
about 2 s of import each; the whole bridge builds in 85 s wall, 186 s of CPU, before the start
modules):

| module | lines | build (s) | what |
|---|---|---|---|
| `State` | 68 | 2.5 | Sail's state, `readReg`/`writeReg` |
| `Gen/Xregs` | 539 | 7.8 | generated: x1..x31, `rX`/`wX` by 32-way split |
| `Rel` | 329 | 6.7 | `Inv`, `expect`, `Rel`, `Frame`, register writes |
| `Instr` | 134 | 3.0 | `Instr.toSail`, results, `ExecRel` |
| `Norm` | 147 | 4.7 | `currentlyEnabled` under `Rel`, `sail_simp`, `to_bits_truncate_eq` |
| `Mem` | 314 | 5.6 | bytes, memory map, `mem_read`/`mem_write_value`/`vmem_read`/`vmem_write` |
| `ExecAlu` | 59 | 4.2 | LUI, AUIPC, ITYPE, shifts, RTYPE |
| `ExecCtl` | 141 | 3.0 | `jump_to`, JAL, JALR, branches, FENCE |
| `ExecMem` | 90 | 3.5 | loads and stores |
| `Exec` | 101 | 15 | `exec_classI`, `nextPC` stays even |
| `DecodeBase` | 159 | 7.1 | the decoder's helpers and `dec_leaf` |
| `DecodeA` | 143 | 14 | 28 opcodes |
| `DecodeB` | 52 | 19 | OP-IMM, OP |
| `DecodeC` | 64 | 32 | MISC-MEM, SYSTEM |
| `Decode` | 70 | 3.1 | `ext_decode_eq` |
| `StepBase` | 199 | 4.2 | counters, interrupts, fetch, `tick_clock` |
| `Step` | 257 | 5.9 | `StepI`, `StepOK`, `try_step_of`, `try_step_eq` |
| `Loop` | 92 | 6.1 | Sail's generated loop: `loop_eq`, `loop_while_add`, `loop_prefix` (no copy since patch 0002) |
| `Run` | 273 | 5.8 | `archRunN`, `ClassIRun`, `StepSound`, `StepRun`, `RunOf`, `arch_eq_sail_on_run`, `arch_eq_sail_on_of`, `arch_eq_sail_on_classI`, `sail_loop_on_classI` (0.8 s unloaded since M4's device accesses) |
| `FastSail` | 161 | 3.3 | `archRunN_agree`, `engine_eq_sail_on_run`, `engine_eq_sail_on_of`, `fast_eq_sail_on_classI`: M2.3 composed with M2.4 (0.5 s unloaded) |
| `Reset` | 637 | 49 | the step lemmas, the start functions, `RegsAtReset`, `startSeq_rel` |
| `OracleStart` | 141 | 32 | the oracle's registers (27 s: one lookup through 166 inserts per register) and memory, `oracle_start_rel` |
| `EndToEnd` | 189 | 3.2 | `engine_eq_sail_from_image`, `lift_eq_sail_from_image` (and their `_run` and `_of` forms) (0.5 s unloaded) |
| `ClassIM` | 295 | 1.4 | M4: ClassI and M, `StepIM`, `ClassIMRun`, the step, run, engine and end-to-end theorems for them (measured on an unloaded machine) |
| `Device` | 604 | 4.3 | M4: Sail's CLINT and HTIF code under `Rel` (`Rel.mem_read_mmio`, `Rel.mem_write_value_mmio`, `Rel.setHtif`), the one-access `vmem` lemmas, `DevOK` (unloaded) |
| `ISemSailDev` | 227 | 2.2 | M4: G2's route with the devices: `sailSimAcc`, `sail_semOf_sound_dev` (generated) and its control, `exec_isemD`, `exec_dev` (unloaded) |
| `RunEnd` | 294 | 0.6 | M4: runs to the program's end, once for any `StepRun` steps (unloaded) |
| `ClassIMD` | 373 | 1.5 | M4: ClassI, M and devices: `decode_loadOK`, `StepD`, `StepDR`, `ClassIMDRun`, `ClassIMDEnd`, the step, run, engine and end-to-end theorems, to the end (unloaded) |
| `ISemSailReadCfg` | 237 | 3.8 | G5a: the reading's configuration (`sailRead`), `ReadSide`, `vreadS`/`vwriteS` and their equations under `Rel` (`Rel.vmem_read_acc`, `Rel.vmem_write_acc`), four spelling lemmas (measured 2026-12-12, development machine under load) |
| `ISemSailRead` | 289 | 50 | G5a: the tables: Sail's `execute` read on 90 kinds, each checked against the generated `ISemTerms.lean`, 83 proved (`sail_read.<NAME>`), `sail_semOf_read`, `sail_semOfC_read` (same machine) |
| `Audit` | 259 | 0.4 | the gate (212 lines) (unloaded; 807 lines and 272 s since G5a, under load) |

A control: `RV32_Arch_Model` with SLT and SLTU swapped (a scratch copy) fails `exec_RTYPE` on both, so the
audit does not build.

## The engines (M2.5): one interface for the simulators

The route's simulators are LIFT engines (`IsaEngine`, `pass/ISA/Shared/LIFT/Engine.lean`; the
format, the theorems and how to add one: `pass/ISA/formats/isa_engine.md`). A driver, the lockstep
harness and the proofs use them through one interface: `load` an image, `run` at most `n` steps (the
state, why it stopped, the steps left), `runStats` (the same run with the engine's counters),
`view` (`RV32_Arch_Model`'s state and the tick count), `commitLine`, and checkpoints (none yet, M6).

| engine | what | its run | counters |
|---|---|---|---|
| `fast` (default) | `Fast_Engine`, unchanged | `Fast_Engine.run`, the same compiled loop as before M2.5 | `fast`, `slow` |
| `arch` | `RV32_Arch_Model` itself, the reference; slow, linear in the run's length | `runByStep` on `archStep`: `RV32_Arch_Model.driverStep` on the view (the machine reading the page table of the bytes written, then the image; `Arch_Engine.driverStepFP`, which also gives the bytes of the step's store from the instruction it decoded), those bytes folded into the table, the registers read into an array | `arch` |
| `generated` (G3) | `Fast_Engine`'s state, guards and decoder, then the functions generated from the `ISem` terms (`Generated_Engine/Funs.lean`), else `Fast_Engine`'s slow path | `Generated_Engine.genRun`, `Fast_Engine.loop` with `Generated_Engine.genStepF` | `generated`, `slow` |
| `fast+cache` (M5b's `cached`) | the cache dispatch over `Fast_Engine`'s hand-written arms: `Fast_Engine`'s state, guards, arms and slow path, with a decode cache (`Cache_Dispatch/Step.lean`); HTIF's `done` tested only after a slow step | `Cached_Engine.run` = `Cache_Dispatch.run .hand` | `fast+cache`, `slow` |
| `fast+block` (M5c's `block`) | the block dispatch over the hand-written arms: `Fast_Engine`'s state with the decode cache and its step, and basic blocks over the cache (`Block_Dispatch/Step.lean`): the guards, the interrupt test, the fuel test and the counters once per run of blocks | `Block_Engine.run` = `Block_Dispatch.run .hand` | `fast+block`, `slow` |
| `generated+cache`, `generated+block` (G4) | the cache and the block dispatch over the generated arms | `Cache_Dispatch.run .generated`, `Block_Dispatch.run .generated` | the engine's name, `slow` |

RV64 has the same seven engines, with the same names, knobs, selector and counters (`LIFTRV64Sail/Engine.lean`,
`lift_run64 engine:<name>`, its own lockstep `tests/rv64_engine_lockstep_test.sh`): `README_RV64.md`, "The
simulator".

- **The contract** (`EngineSound.lean`): each engine proves that its run, seen through `view`, is
  `RV32_Arch_Model`'s driver loop (`fastEngine_run_view`, `archEngine_run_view`, `generatedEngine_run_view`, `cachedEngine_run_view`,
  `blockEngine_run_view`, M2.3's
  form). `generated`'s step needs no proof per instruction: each arm is the compiler's theorem
  (`compileRun_arch`), `semOf.sound` and the decoder's facts (`Generated_Engine/Sound.lean`, `genStepF_spec`).
- **The Sail result, once** (`Sail_Bridge/FastSail.lean`): `engine_eq_sail_on_classI` holds for every
  engine with the contract. A new engine proves its contract and gets the theorem, with no proof
  about Sail.
- **The knobs (G4)** (`Engine_Knobs.lean`, `knobEngine`): the six engines other than `arch` are an instruction
  code (`fast`: `Fast_Engine`'s hand-written arms; `generated`: G3's) and a dispatch (`step`, `cache`, `block`),
  spelled with `+` (`engine:generated+block`, a later word overriding an earlier one). What a dispatch needs
  from a code is one contract (`Instruction_Code/Contract.lean`), proved once per code (`handContract`,
  `generatedContract`); each dispatch is proved once over any code with it (`Step_Dispatch`, `Cache_Dispatch`,
  `Block_Dispatch`), and every combination has the engine contract by instantiation (`knobEngine_sound`).
- **The selector:** `lift_run engine:fast|arch|generated|fast+cache|generated+cache|fast+block|generated+block`;
  `selectEngine_run_image` says the selected engine runs `RV32_Arch_Model`'s driver loop from `RV32_Arch_Model.init` on the
  image's memory, for every image. `cache` and `block`, the old engines' words, are knob spellings of
  `fast+cache` and `fast+block`. The selector's theorems cover every spelling, since they speak of whatever
  `selectEngine` returns. The deprecated aliases `gen` and `cached` were removed once the census used the
  canonical names; the lockstep test checks that the selector refuses them.
- **From an image to Sail, end to end** (`Sail_Bridge/EndToEnd.lean`): `lift_eq_sail_from_image` joins the
  selector, the loader, the start (`oracle_start_rel`) and `engine_eq_sail_on_classI`.
- **The harness, once** (`EngineLockstep.lean`): any two engines step by step. `fast_lockstep` is
  it on (`fast`, `arch`); `engine_lockstep <A> <B>` on any pair, with its control (perturbed views,
  broken copies of an engine) and whole runs by each path `lift_run` takes. The Sail oracle's
  lockstep (`lift_lockstep`, lake only) is separate and prints the same format.

## `RV32_Arch_Model` as `ISem` terms (milestone G1)

`ISem` (`pass/ISA/Shared/LIFT/ISem.lean`) is an IR for what one instruction does. G1 adds an
equivalent view of `RV32_Arch_Model` in it; `RV32_Arch_Model` itself is unchanged, and so is every proof about it.
(Since G5a the terms are read off Sail instead, and `RV32_Arch_Model.execute` runs them: below, "`RV32_Arch_Model`'s
instructions generated from Sail". The table, the reifier and the theorems' statements of this section are
kept; the hand-written bodies G1 read are the cross-check.)

- **The interface** (`ISemIface.lean`, `archIface`): `RV32_Arch_Model`'s machine as an `ISem` state. The pc is
  `PC`, the fall-through pc `nextPC`, a pc update `set_next_pc`; registers are `rX_bits`/`wX_bits`;
  memory is `mem_read`/`mem_write_value` at the address zero-extended to 34 bits (Bare translation,
  `translateAddr_eq`); CSRs are `read_CSR`/`write_CSR`. A trap with cause `e` and value `v` is Sail's
  `Memory_Exception v e` (`toResult`). `archRun t env m` runs a term on a machine.
- **The terms** (`ISemTerms.lean`): one table row per instruction kind: its fields and the `RV32_Arch_Model`
  instruction they make. `isem_table` reads `RV32_Arch_Model.execute` on each row into a term `sem_<NAME>`
  and proves `sem_<NAME>.eq`; it also makes `archTable` (the rows with their proofs) and `semOf`
  (the term of an instruction, `none` outside the table) with `semOf.sound`:
  ```lean
  theorem execute_eq_isem {i : Instr} {x : Inst LIFTRV.isemSig ExceptionType} (h : semOf i = some x)
      (m : Machine) : execute m i = archRun x.t x.env m
  ```
- **What is hand-written:** the rows, the reifier's configuration (`archReify`), and 8 lemmas
  about `RV32_Arch_Model`'s helpers (Bare translation; `access`; `bool_to_bits`; `shift_right_arith`; Sail's
  DIV, DIVU, REM, REMU formulas on `Int`), and since M4 7 more (the CSR operation's and the privilege's
  comparisons with CSRRW and Machine, WFI's `mstatus.TW` as a bit of the low word). No term is.
- **The CSR and system instructions** (M4): 16 more rows (CSRRW, CSRRS, CSRRC and their immediate forms,
  ECALL, EBREAK, MRET, SRET, WFI, FENCE.I, FENCE.TSO, the reserved fences, ILLEGAL), 62 in all. `ISem`
  grew in place for them (the privilege, the CSR access check, CSR reads and writes at a computed number,
  the trap return, the outcomes `illegal`, `wait`, `trapAt`) and so did `archIface` (`priv`, `csrOK`,
  `xret`) and `toResult`; the 46 old terms are unchanged. A `match` on the privilege becomes `ite`s on
  `Expr.priv`, and the proofs case on the privilege where a branch reads it. `semOf` lists the rows with
  no field first (the match compiler's splitter, which `split` uses on `semOf`, is slow on a field-less
  pattern after many others).
- **Cost:** the 62 terms, their proofs, the table and `semOf` build in about 12 s.
- **Next:** `Fast_Engine` compiled from the terms (G3), `pass/ISA/Generator/README.md`. The bridge to Sail
  through the terms is G2, below.

## The bridge through `ISem` (milestone G2)

M2.4 proved `RV32_Arch_Model` = Sail with one hand-written lemma per instruction family. G2 proves it through
the `ISem` terms, in three parts; `RV32_Arch_Model`, Sail, `Rel` and every M2.4 theorem are unchanged.

- **Sail's state as an `ISem` state** (`Sail_Bridge/ISemSail.lean`, `sailIface`), from Sail's own
  operations: the pc and `nextPC` are the values of Sail's `readReg`; a pc update is `nextPC`
  written (Sail's `set_next_pc`); registers are `rX_bits` and `wX_bits` (`setX`); memory is Sail's
  `mem_read` and `mem_write_value` at the address zero-extended to 34 bits; CSRs are `read_CSR` and
  `write_CSR`. The interface is pure while Sail is a monad: a read that fails in Sail gives a default,
  and `Rel` says that the reads the terms make succeed. `sailRun t env s` runs a term on Sail's
  state and returns Sail's own result type.
- **1. The simulation, once for every term** (`sail_sim`, `sail_sim_run`). The ISA-independent
  `Stmt.run_sim` (`pass/ISA/Shared/LIFT/ISemSim.lean`) is proved by induction on `Stmt` and `Expr`
  from a simulation `Sim`: one lemma per interface operation. Its RISC-V instance `sailSim` (`Rel`
  with the frame) takes them from M2.4: `Rel.readReg`, `Rel.rX_bits`, `Rel.wX`, `Rel.setNextPC`,
  `Rel.mem_read`, `Rel.mem_write_value`, `Rel.writeBytes`, and Sail's `read_CSR` on `misa`.
  ```lean
  theorem sail_sim (h : Rel a s) (t : Stmt LIFTRV.isemSig RV32_Arch_Model.ExceptionType Γ) (env : Env Γ)
      (hc : t.csrsIn csrRd csrWr = true) (hok : t.AccessOK archIface memOK a env a) :
      (t.run sailIface env s).1 = (t.run archIface env a).1 ∧
        Rel (t.run archIface env a).2 (t.run sailIface env s).2 ∧ Frame s (t.run sailIface env s).2
  ```
- **2. Sail's `execute` is each term on Sail, generated** (`Sail_Bridge/ISemSailTerms.lean`):
  ```lean
  theorem sail_semOf_sound {i x} (hx : semOf i = some x) (h : Rel a s) (hs : ExecSide a i) :
      LeanRV32IMC.Functions.execute (Instr.toSail i) s = sailRun x.t x.env s
  ```
  Its 46 cases come from G1's `semOf` (`split`); each is closed by `isem_bridge sailBridge`, the
  reifier's proof run with Sail's configuration (`pass/ISA/Shared/LIFT/ISemBridge.lean`,
  `Sail_Bridge/ISemSailReify.lean`): both sides are simplified with `RV32_Arch_Model`'s simp set, Sail's
  definitions and spellings, the monad's rewriting lemmas, and Sail's actions under `Rel` and the
  side condition (each primitive's value and state: `rX_bits`, the pc reads, `jump_to`,
  `update_elp_state`, `is_fiom_active`, `vmem_read`/`vmem_write` on a `MemOK` access); then every
  `if` is split and each case closes by `rfl`. Sail's monad is stepped through by rewriting
  (`sail_bind_apply`: a `bind` applied to a state is a `match` on the first result), never by
  unfolding `bind` in the proof. The program is not trusted: the kernel checks each case, and
  `#isem_bridge_refuses` (in the same module) fails the build if the program proves Sail's ADD
  against SUB's term or Sail's LW against LH's.
- **3. The composition** (`exec_isem`): G1's `execute_eq_isem`, then 1, then 2:
  ```lean
  theorem exec_isem (h : Rel a s) {i : RV32_Arch_Model.Instr} (hi : (semOf i).isSome = true) (hs : ExecSide a i) :
      ExecRel a s i
  theorem exec_M (h : Rel a s) (i : RV32_Arch_Model.Instr) (hi : mKind i = true) : ExecRel a s i
  theorem exec_classI_isem (h : Rel a s) (i : RV32_Arch_Model.Instr) (hi : classI i = true) (hs : ExecSide a i)
      (hu : ∀ imm rs1 rd, i ≠ .LOAD imm rs1 rd true 4) : ExecRel a s i
  ```
  `exec_M` is new proved coverage (part of M4): the 8 kinds of M, with no side condition.
  `exec_classI_isem` is M2.4's `exec_classI` on this route, for every ClassI instruction but LWU.
- **What is hand-written:** the interface and the simulation's operation lemmas (from M2.4's), the
  configuration, and 14 short lemmas about Sail's code (`ISemSailReify.lean`): the monad's `bind`,
  `pure` and `assert`, the pc and `nextPC` reads, `update_elp_state`, `vmem_read`/`vmem_write` under
  `MemOK`, Sail's arithmetic shift right on 32 bits, its integer power, and two bit facts (JALR's
  cleared bit 0, the alignment test in the terms' form). Nothing per instruction is.
- **Cost:** the three modules build in about 9 s with lake (`ISemSailTerms`, the 46 generated proofs
  and the control, 8 s); a cold lake build of the bridge's gate, the Sail model included, takes 83 s
  at a 2.6 GiB peak.
- **Not covered here:** a misaligned load or store and an access to a device or to no memory (excluded
  by `MemOK`). M steps in the step and run theorems are proved since M4's first slice, the device
  accesses that succeed since M4's device accesses, the accesses that trap since M4's traps, and the
  CSR and system instructions since M4's CSR slice (below).

## `RV32_Arch_Model`'s instructions generated from Sail (milestone G5a)

Since G5a `RV32_Arch_Model.execute` runs `ISem` terms read off Sail's own `execute_*`, not hand-written bodies
(`pass/ISA/Generator/README.md`, "G5a"). Only the control layer (fetch, decode, traps, interrupts, the CSR file,
MRET's handler, the memory map) stays written by hand.

- **The reading** (`pass/ISA/Shared/LIFT/ISemRead.lean`; RISC-V's configuration `Sail_Bridge/ISemSailReadCfg.lean`,
  its tables `Sail_Bridge/ISemSailRead.lean`): G1's symbolic execution run on Sail's `execute` under `Rel` and the
  reading's side condition `ReadSide`, stepping through Sail's monad with G2's lemmas under `Rel`. It reads the
  62 kinds of G1's table and the 28 compressed kinds.
- **The generated module** `LIFTRV32Sail/ISemTerms.lean` (`pass/ISA/Generator/gen_isem_terms.py`): the 90 terms, the
  dispatches `semOf` (62 kinds) and `semOfC` (28), no Sail import. The bridge's build checks every term against the
  reading (`isem_read_table`); `tests/bridge_test.sh` checks the file is what the script writes.
- **`RV32_Arch_Model.execute`** (`RV32_Arch_Model/Exec.lean`): the term of `semOf i` or `semOfC i`, run by `archRun`; on an
  instruction no decoder makes and no term covers (a load or store of a width other than 1, 2 or 4 bytes, LWU, the
  four `mul_op` forms the decoder never gives, `C_UNSUPPORTED`), M2.1's hand-written body.
  ```lean
  def execute (m : Machine) (i : Instr) : ExecutionResult × Machine :=
    match semOf i with
    | some x => archRun x.t x.env m
    | none =>
      match semOfC i with
      | some x => archRun x.t x.env m
      | none => execute_hand m i
  theorem execute_eq_hand (m : Machine) (i : Instr) : execute m i = execute_hand m i
  ```
- **The cross-check:** M2.1's bodies (`RV32_Arch_Model/Exec_Hand.lean`, `execute_hand`) equal the generated terms
  (`execute_hand_eq_isem`, `execute_hand_eq_isemC`: G1's proof procedure per row), hence `execute_eq_hand`. Every
  proof written against the hand-written bodies (M2.3, M2.4's per-family lemmas, a core profile's proof) goes through
  `execute_eq_hand` (and `execRel_hand` for `ExecRel`); no theorem statement changed. G1's theorems
  (`semOf.sound`, `execute_eq_isem`, `sem_<NAME>.eq`, `archTable_sound`, `execute_expandC`) keep their statements
  and now hold by definition (`isem_row_eqs` makes the per-row equations).
- **The bridge per instruction** is the reading's proof: Sail's `execute` on each kind is its term run on Sail's
  state, under `Rel` and `ReadSide` (`sail_read.<NAME>`, by `isem_read_bridge sailReadProof`, for the 55 kinds of
  RV32I, M and the system instructions but MRET and the 28 compressed kinds; MRET and the six CSR kinds by
  `ISemSailSys.lean`'s theorems, whose trap-return fact and case splits are written by hand as in G2):
  ```lean
  theorem sail_semOf_read {i x} (hx : semOf i = some x) (h : Rel a s) (hs : ReadSide a i) :
      LeanRV32IMC.Functions.execute (Instr.toSail i) s = sailRun x.t x.env s
  theorem sail_semOfC_read {c x} (hx : semOfC c = some x) (h : Rel a s) (hs : ReadSide a c) :
      LeanRV32IMC.Functions.execute (Instr.toSail c) s = sailRun x.t x.env s
  ```
  `ReadSide` accepts every access G2's four side conditions accept (RAM, a device register, misaligned,
  faulting), so one statement covers what `sail_semOf_sound`, `_dev`, `_mis` and `_fault` cover; those and every
  G2 and M4 theorem are unchanged. With `RV32_Arch_Model.execute` the term run, G2's composition `exec_isem` (the
  simulation theorem, then the reading's equation) is the bridge lemma per instruction.
- **Unchanged:** the 56 terms of RV32I, M and the system instructions are G1's node for node, so `generated`'s 46
  functions, its code and its contract are unchanged; `fast` does not use `RV32_Arch_Model.execute` but on its slow path.
- **Cost** (`.build-proj.sh` on the development machine under load): `ISemTerms` builds in 14 s (G1's table and
  proofs: 33 s), `RV32_Arch_Model/Exec` (the cross-check) in 25 s (M2.1's bodies: 1.3 s); the bridge's
  `ISemSailRead` (90 readings, 83 proofs) in 50 s with lake (the cost table above).
- **Speed:** `fast` and `generated` run C byte for byte the same as before (their loops, the per-step helpers and
  the generated functions; only each module's initializer call differs). Two A/B rounds on M0's four workloads
  (pinned CPU, 5 and 7 rounds, medians of `lift_run`'s own timer) put the new binary 1.4 to 3.3% slower for `fast`
  and 1 to 7% for `generated`. Relinking the old binary's own objects in shuffled orders moves `fast` by up to 3.4%
  on the same workloads (crc, memcpy), so the difference is within what code placement alone does. `arch` and the
  slow path now interpret the terms (`archRun`) instead of running hand-written functions; M0's workloads take two
  slow steps each.

## The CSR and system instructions (milestone M4)

G1's table grew by 16 kinds (above); G2 covers them on the same route, under `Rel` alone.
- **Sail's CSRs and MRET under `Rel`** (`Sail_Bridge/Csr.lean`, imported by `ISemSail.lean`: the simulation
  needs it): `Rel.checkCsr`, Sail's access check equal to `RV32_Arch_Model`'s for every CSR number (the 60 numbers
  `is_CSR_accessible` names, by rewriting; every other one `false` in both, Sail's as an equation of
  actions); `Rel.readCsr` on the 27 accessible CSRs; `Rel.writeCsr` on the 16 writable ones, each
  legalization equal to `RV32_Arch_Model`'s and `Inv` kept (`legalize_mstatus_mpp`, `legalize_mstatus_mprv`,
  `legalize_tvec_mode`); `Rel.exception_handler_mret` (`Inv` kept: MPP was 0b00 or 0b11).
- **The interface and the simulation** (`ISemSail.lean`): `sailIface`'s privilege, check and trap return
  are Sail's own (`privLevel_to_bits` of `cur_privilege`, `check_CSR`, `exception_handler … CTL_MRET`);
  `sailSim` (and `sailSimAcc`, `sailSimT`) prove the new `Sim` fields from the lemmas above.
- **Sail's `execute` on each new kind** (`ISemSailSys.lean`): the bridge tactic with `sailBridgeSys`
  (Sail's system instructions; the privilege, which it cases on where a branch reads it); for MRET and
  the CSR instructions the equations above are put in its context first.
- **Composition:** the old theorems over `semOf` take the new rows (`sail_semOf_sound`, `semOf_csrs`,
  `semOf_accessOK` and the device and trap forms), and `exec_sys` gives `ExecRel` for every new kind.
- **In the step and run theorems** (`Sail_Bridge/ClassS.lean`): `exec_result_isem` (from G1: an `ISem` kind's
  `execute` returns one of `toResult`'s five forms), and a producer of `StepAgree` for each result the
  earlier steps did not have: `StepIllegal` (`try_step_illegal`: both `try_step`s run `handle_exception`
  with the instruction's bits, slice 2's `Rel.handle_exception`), `StepCtl` (`try_step_ctl`: ECALL's
  `Trap` through slice 2's `Rel.exception_handler_trap`, then `set_next_pc`), `StepWait` (`try_step_wait`:
  `wait_is_nop`, the step counted as retired, the machine after it `stepResult`); a retiring CSR access,
  MRET or fence is `StepOK`, EBREAK `StepTrap`. `StepS.agree` picks the right one; `ClassSRun := RunOf
  StepSR`, `ClassSEnd := RunEndAny StepSR StepSE`, and the run, engine and end-to-end theorems are
  instances of the generic ones (`StepRunAny`, `StepEndAny`), as for ClassIMT:
  ```lean
  theorem lift_eq_sail_to_end_from_image_classS {name : String} {b : AnyEngine RefState}
      (hsel : selectEngine name = .ok b) (img : HDLProof.Run.Image) (tohost : Option Nat)
      (heven : img.entry % 2 = 0) (n : Nat) (hc : ClassSEnd n (archStart img tohost)) :
      ∃ a' i' s', Rel a' s' ∧ a'.htif.done = true ∧
        (∀ r, (startSeq img.entry tohost >>= fun _ => loop.while_0 (n + 1 + r) (0, 0))
            (startState img ramKiB) = .ok (i', 0) s') ∧
        (n + 1 ≤ 2 ^ 62 → (startSeq img.entry tohost >>= fun _ => loop ()) (startState img ramKiB) = .ok () s') ∧
        ∀ r, b.engine.view (b.engine.run (b.engine.load img tohost) (n + 2 + r)).1 =
            (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock a', 0) else (a', i' + 1)) ∧
          (b.engine.run (b.engine.load img tohost) (n + 2 + r)).2 = (.done, r + 1)
  ```
  (`Oracle.` prefixes dropped here), and `lift_exit_eq_sail_to_end_classS` states the verdict. Every
  ClassIMT run is a ClassS run (`ClassIMTRun.toClassSRun`, `ClassIMTEnd.toClassSEnd`), so these contain the
  ClassIMT theorems. Sail's monad stepped by rewriting (`sail_rw`).
- **Cost:** `ClassS` 1.4 s with lake; the bridge's gate has 480 lines, each with only the standard axioms.
- **Not covered:** fetch faults, interrupts (since covered by M4's interrupts and fetch faults, below),
  compressed instructions, the ROM.

## Interrupts and fetch faults in the step (milestone M4)

Every step the run theorems took so far had no pending interrupt and fetched a 32-bit instruction from
RAM. This slice proves the two other ways a step of `RV32_Arch_Model.try_step` and of Sail's `try_step` can go
before `execute`: a pending interrupt, and a fetch that fails.
- **The dispatch:** Sail's `dispatchInterrupt` is `RV32_Arch_Model`'s under `Rel` for every result
  (`Rel.dispatchInterrupt`, `Sail_Bridge/StepBase.lean`, since M2.4: `mip`, `mie`, `mideleg` (0),
  `mstatus.MIE`, the privilege); the earlier steps used its `none` case. `mideleg` is 0, so an interrupt
  is always taken to Machine (`dispatchInterrupt_machine`), and Sail returns `RV32_Arch_Model`'s interrupt
  (`Rel.dispatchInterrupt_some`). An interrupt becomes pending through the CLINT (a store to `msip` or
  `mtimecmp`, `clint_dispatch`) or the driver's `tick_clock` (`mtime` and `mip.MTI`), all proved before.
- **A step that takes an interrupt** (`Sail_Bridge/Interrupt.lean`, `StepIntr`): both `run_hart_active`s
  return `Step_Pending_Interrupt` without fetching; both `try_step`s run `handle_interrupt`, which is
  slice 2's `Rel.trap_handler` with the interrupt bit set (`mcause`, `mepc` the pc, `mtval` 0,
  `mstatus`, Machine mode) and `set_next_pc` of the trap vector (direct, or vectored: the base plus 4
  times the cause) (`Rel.handle_interrupt`); then `tick_pc`; `minstret` not counted (`try_step_intr`,
  the machine after it `intrResult a`).
- **A step whose fetch fails** (`Sail_Bridge/FetchFault.lean`, `StepFetchFault`: no pending interrupt and a
  `FetchFault` fetch): the pc has bit 1 set while C is off (`E_Fetch_Addr_Align`); or the half-word at
  the pc is in a device's region or where there is no device and no memory (`FetchFaultAt`;
  `E_Fetch_Access_Fault` at the pc: the CLINT and HTIF answer only 4- and 8-byte accesses, so a 2-byte
  fetch there faults); or that half-word is a 32-bit instruction's low half from RAM and the one at
  pc + 2 faults the same way (at pc + 2). Sail's `fetch` returns `RV32_Arch_Model`'s error at `RV32_Arch_Model`'s address
  (`Rel.fetch_fault`, with `Rel.mem_read_mmio_fetch` and `Rel.mem_read_none_fetch`, the instruction-fetch
  forms of slice 2's faulting reads); both `try_step`s run `handle_exception` with the address as
  `mtval` (slice 2's `Rel.handle_exception`), then `tick_pc`; `minstret` not counted
  (`try_step_fetchFault`, the machine after it `fetchFaultResult a`). A fetch from the ROM is not one:
  `FetchFaultAt` asks that a parcel outside the devices is outside RAM and the ROM.
- Each is a step `RV32_Arch_Model` and Sail agree on (`StepIntr.agree`, `StepFetchFault.agree`: `StepAgree`), so the
  run theorems take it with no change to the run. `Inv` after the step comes with `Rel`. Sail's monad
  stepped by rewriting (`sail_rw`).
- **The class and the runs** (`Sail_Bridge/ClassSI.lean`): `StepSI`, a ClassS step, a `StepIntr` step or a
  `StepFetchFault` step; `StepSI.agree`; `ClassSIRun := RunOf StepSIR`, `ClassSIEnd := RunEndAny StepSIR
  StepSIE`, and the run, engine and end-to-end theorems, instances of the generic ones (`StepRunAny`,
  `StepEndAny`), each the `_classS` statement with `ClassSIRun`/`ClassSIEnd`:
  `lift_eq_sail_to_end_from_image_classSI`, `lift_exit_eq_sail_to_end_classSI`, and the others of the
  table above. Every ClassS run is a ClassSI run (`ClassSRun.toClassSIRun`, `ClassSEnd.toClassSIEnd`).
- **Cost:** `Interrupt` 0.6 s, `FetchFault` 0.9 s, `ClassSI` 2.6 s with lake; the bridge's gate has 536 lines,
  each with only the standard axioms.
- **Not covered:** compressed instructions (the oracle's `traps` runs one, so its run is outside the class;
  covered since M4's C slice, below); a fetch from the ROM; a load or store to the ROM.

## M in the step and run theorems (milestone M4, first slice)

G2 proved `RV32_Arch_Model` = Sail on M's `execute` (`exec_M`), but the step and run theorems took ClassI
steps only, through one field, `StepI.classI`. This slice puts M into the whole chain; no existing
statement or definition changes.

- **One development for any steps.** The class enters the step lemma only through the execute lemma
  and the even `nextPC`; the run theorems use a step only through the step lemma, `RV32_Arch_Model.try_step`'s
  result and HTIF left alone. These are now proved once, with M2.4's and M2.5's proofs: `StepOK`,
  `try_step_of`, `arch_try_step_of` (`Step.lean`); `StepSound P`, `RunOf P`, `arch_eq_sail_on_of`,
  `sail_loop_on_of` (`Run.lean`); `archRunN_agree_of`, `engine_eq_sail_on_of` (`FastSail.lean`);
  `engine_eq_sail_from_image_of`, `lift_eq_sail_from_image_of` (`EndToEnd.lean`). The ClassI
  theorems are their instances for `StepI` (`stepI_sound`, `ClassIRun.runOf`).
- **The class with M** (`Sail_Bridge/ClassIM.lean`): `classIM i = classI i || mKind i`; `StepIM` is
  `StepI` with that class; `ClassIMRun` is `RunOf StepIM`. On M the execute lemma is `exec_M`, with
  no side condition (`ExecSide` and `MemSide` are `True`); an M instruction writes only `rd`, so
  `nextPC` stays pc + 4 and HTIF is untouched (`exec_M_nextPC`, `exec_M_htif`). So
  `stepIM_sound : StepSound StepIM`, and each theorem of the chain is an instance:
  ```lean
  theorem try_step_eq_classIM (h : Rel a s) (hs : StepIM a) (n : Nat) :
      ∃ s', try_step n true s = EStateM.Result.ok false s' ∧ Rel (stepResult a) s' ∧ Frame s s'
  theorem lift_eq_sail_from_image_classIM {name : String} {b : AnyEngine RefState}
      (hsel : selectEngine name = .ok b) (img : HDLProof.Run.Image) (tohost : Option Nat)
      (heven : img.entry % 2 = 0) (n : Nat) (hc : ClassIMRun n (archStart img tohost)) :
      -- lift_eq_sail_from_image's conclusion, word for word
  ```
  and `arch_try_step_classIM`, `arch_eq_sail_on_classIM`, `sail_loop_on_classIM`,
  `engine_eq_sail_on_classIM`, `fastEngine_eq_sail_on_classIM`, `archEngine_eq_sail_on_classIM`,
  `fast_eq_sail_on_classIM`, `engine_eq_sail_from_image_classIM`.
- **The new theorems contain the old ones:** a ClassI run is a ClassI-and-M run
  (`ClassIRun.toClassIMRun`). The class is not narrower than M as the decoder makes it: each decoded
  `MUL` has one of the four `mul_op`s `mKind` lists (`decode_MUL_mKind`), and every `DIV` and `REM`
  is in it.
- **Cost:** `ClassIM` builds in 1.4 s with lake. Nothing is proved twice, and no new proof unfolds
  `bind` (the generic forms keep the two top-level unfoldings, of an already computed result, that
  `sail_loop_on_classI` and `engine_eq_sail_from_image` had). The bridge's gate has 126 lines, each
  with only the standard axioms.
- **Not covered:** a run with any step outside ClassI and M: CSR and system instructions, traps,
  interrupts, device and misaligned accesses, compressed instructions (the rest of M4; the device
  accesses that succeed are proved since, below).

## Device accesses and the program's end (milestone M4)

The theorems above stop before any device access, so before a program's final store to `tohost`.
This part of M4 proves the loads and stores that succeed on the CLINT or HTIF, and follows the run
through that store to the program's real end. `RV32_Arch_Model`, `Fast_Engine`, Sail, `Rel` and every existing
statement are unchanged (checked under `pp.all`: the 1637 declarations of the bridge before keep
their types and definitions).

- **The accesses that succeed** (`DevOK`, `Sail_Bridge/Device.lean`): 4 bytes, aligned, at one of the
  seven registers a 32-bit access reaches (`devReg`): the CLINT's `msip`, `mtimecmp` and its high
  half, `mtime` and its high half, and HTIF's `tohost` and `tohost + 4`. RV32's loads and stores are
  1, 2 or 4 bytes and the devices answer only 4 or 8, so these are LW and SW; every other device
  access faults (the traps are M4's next part). `DevOK.read_ok`, `DevOK.write_ok`: against `RV32_Arch_Model`'s
  own code, these accesses succeed, whatever the data.
- **Sail's device code under `Rel`**, for every 4-byte data access in a device's region, faults
  included: `Rel.mem_read_mmio` (`clint_load`, `htif_load`) and `Rel.mem_write_value_mmio`
  (`clint_store` with `clint_dispatch`, `htif_store` with its command: device 0 sets `done` and
  `exit_code` when payload bit 0 is set, device 1 runs `reset_htif`). An HTIF write is related by
  one lemma for any HTIF update (`Rel.setHtif`). The proofs step Sail's monad by rewriting:
  `bind_apply` (a `bind` applied to a state is `bindRes`, a named `match`, so a `bind` moves into an
  `if`'s branches), `map_apply`, core's `ExceptT` lemmas for Sail's early returns; Sail's reads after
  its own writes go through the register map (`readReg_apply`, `setReg_get_same`/`_ne`). Only
  `bind_apply` unfolds `EStateM.bind`, once, on an abstract action (as G2's `sail_bind_apply`).
- **G2's route, widened** (`Sail_Bridge/ISemSailDev.lean`): the simulation with the memory predicate
  `accOK` (`MemOK` or `DevOK`), its memory fields proved on the device paths (`sailSimAcc`); the
  per-kind theorem for the loads and stores at a device, generated by the bridge tactic with the
  device lemmas (`sail_semOf_sound_dev`; its control refuses Sail's LW against LH's term and SW
  against SH's); the composition `exec_isemD` (`ExecSideD`: `ExecSide` or `DevSide`) and `exec_dev`.
- **Steps that write HTIF.** `StepSound` asks that a step leave HTIF alone, which a store to
  `tohost` does not. The run theorems need only that HTIF has not signalled the end after the step:
  `StepRun P` (`Run.lean`). The run, engine and end-to-end theorems are proved once for it
  (`…_run`), and the `StepSound` forms are their instances, statements unchanged (as M4's first slice
  did with `StepI`). The `…_run` proofs are the `…_of` proofs moved, with `hP.done` for `hP.htif`;
  they keep their M2.4 steps (`sail_simp`). The new proofs of this part rewrite only.
- **The class** (`Sail_Bridge/ClassIMD.lean`): `StepD` is `StepIM` with the memory side `MemOK` or
  `DevOK`; its execute lemma `exec_classIMD`; a decoded load is never the RV64 LWU (`decode_loadOK`),
  so a load at a device is LW, which has an `ISem` row. `StepDR` (HTIF still running after the step)
  is a `StepRun` class; `StepDE` is a step that sets `done`. `ClassIMDRun := RunOf StepDR`,
  `ClassIMDEnd := RunEnd StepDR StepDE`; a ClassI-and-M run from a running HTIF is a `ClassIMDRun`
  (`ClassIMRun.toClassIMDRun`).
- **The program's end** (`Sail_Bridge/RunEnd.lean`). From the code: Sail's loop body, after `try_step`,
  reads `htif_done`; when it is set it reads the exit code and returns the loop variables unchanged,
  with no clock tick (`loopBody_end`), and the loop's condition stops it (`loop_while_done`).
  `RV32_Arch_Model.driverStep`, the engines' step, ticks on every second step and does not look at `done`; the
  engines' run stops at `done` before the next step, with `.done`. So the statement is:
  ```lean
  theorem lift_eq_sail_to_end_from_image_classIMD {name : String} {b : AnyEngine RefState}
      (hsel : selectEngine name = .ok b) (img : HDLProof.Run.Image) (tohost : Option Nat)
      (heven : img.entry % 2 = 0) (n : Nat) (hc : ClassIMDEnd n (archStart img tohost)) :
      ∃ a' i' s', Rel a' s' ∧ a'.htif.done = true ∧
        (∀ r, (startSeq img.entry tohost >>= fun _ => loop.while_0 (n + 1 + r) (0, 0))
            (startState img ramKiB) = .ok (i', 0) s') ∧
        (n + 1 ≤ 2 ^ 62 → (startSeq img.entry tohost >>= fun _ => loop ()) (startState img ramKiB) = .ok () s') ∧
        ∀ r, b.engine.view (b.engine.run (b.engine.load img tohost) (n + 2 + r)).1 =
            (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock a', 0) else (a', i' + 1)) ∧
          (b.engine.run (b.engine.load img tohost) (n + 2 + r)).2 = (.done, r + 1)
  ```
  (`Oracle.` prefixes dropped here). `Rel` holds between Sail's final state and `RV32_Arch_Model`'s machine
  after the last step; the engine's view is that machine, or `tick_clock` of it when the last step
  falls on a tick (only `mcycle`, `mtime`, `mip` differ; claiming `Rel` with the view would be false
  then). With fuel `n + 2 + r` the engine reports `.done` with `r + 1` steps left, so `lift_run` (fuel
  `max`) prints `steps = n + 1`. `lift_exit_eq_sail_to_end_classIMD` states the verdict:
  Sail's `htif_done` holds, and its `htif_exit_code` and `minstret` are the engine's view's.
- **Cost:** `Device` 4.3 s, `ISemSailDev` 2.2 s, `RunEnd` 0.6 s, `ClassIMD` 1.5 s with lake on an
  unloaded machine; the bridge's gate has 212 lines, each with only the standard axioms.
- **Not covered:** faulting device accesses and misaligned accesses (a trap in the step: proved since,
  below), the ROM (see "What is proved, and what is not"), CSR and system instructions, interrupts,
  compressed instructions; a run that leaves the class before its end.

## Traps in the step (milestone M4)

Until now every step the proofs took retired. This part of M4 proves Sail's entry into a synchronous
exception equal to `RV32_Arch_Model`'s once, the loads and stores that trap, and a step whose instruction traps,
and widens the run, engine and end-to-end theorems to runs that may take such steps. `RV32_Arch_Model`, `Fast_Engine`,
Sail, `Rel` and every existing statement are unchanged (checked under `pp.all`: 1841 of the 1844
declarations of the bridge keep their types and definitions; the other 3 are the compiler's
auxiliary matchers of old pattern-matching proofs that are now instances of the new forms).

- **The trap path** (`Sail_Bridge/Trap.lean`). From the code (`RV32_Arch_Model/Trap.lean`; Sail's `SysControl.lean`,
  `SysExceptions.lean`): `exception_delegatee` reads `medeleg` (0 under `Rel`) and S (off), so every
  trap goes to Machine; `trap_handler` writes `mcause`, three times `mstatus` (each write reads the
  last), `mtval`, `mepc` and the privilege, then runs `track_trap`'s callbacks and returns
  `prepare_trap_vector` of the new `mcause`. `Rel.trap_handler` relates `RV32_Arch_Model`'s machine after each of
  Sail's eight writes (`Rel.setReg`, the invariants kept: MPP becomes the old privilege's 0b00 or 0b11,
  MPRV and `mtvec` are not written); Sail's reads after its own writes go through the register map.
  The callbacks look `mstatus`, `mstatush`, `mcause`, `mtval` and `mepc` up in Sail's CSR name map (a
  string match), which the kernel checks by evaluation (`csr_name_mepc` and the others, `rfl`).
  `Rel.exception_handler_trap` (any privilege, cause, value and pc) and `Rel.handle_exception` (the
  trap of a fault at the pc) follow. **Where the models differ:** on a reserved `mtvec` mode `RV32_Arch_Model`'s
  `prepare_trap_vector` returns 0 and Sail's stops with `internal_error "Invalid tvec mode"`. No new
  side condition: `Rel`'s `Inv.mtvec` already says the mode is direct or vectored, `RV32_Arch_Model.init` has
  `mtvec = 0`, and Sail's `legalize_tvec` keeps the old mode on a write of a reserved one. Sail's other
  assertions on the path (delegation to Supervisor, the User and virtual privileges in `trap_handler`)
  are unreachable, the delegatee being Machine.
- **The loads and stores that trap** (`Sail_Bridge/Fault.lean`), next to `MemOK` and `DevOK`: `MisOK` (the
  address is not a multiple of the width) and `FaultOK` (aligned, and in a device's region but not one
  of the seven registers of `DevOK`, a 1- or 2-byte access included, or where there is no device and no
  memory). `FaultOK.read_err` and `FaultOK.write_err` prove against `RV32_Arch_Model`'s own code that such an
  access faults and changes nothing; an access that ends exactly at `tohost` is in HTIF's window and
  faults in both models. Under `Rel`, Sail's code gives the same: the 4-byte device faults through the
  device lemmas (`Rel.mem_read_mmio`, `Rel.mem_write_value_mmio`, the state after a write being Sail's
  own, `devWrite`), the 1- and 2-byte device accesses (`Rel.mem_read_mmio_narrow`,
  `Rel.mem_write_value_mmio_narrow`: the devices answer 4 and 8 bytes only, and HTIF's store returns
  before any write) and the accesses to no device (`Rel.mem_read_none`, `Rel.mem_write_value_none`) new;
  the virtual accesses (`Rel.vmem_read_fault`, `Rel.vmem_write_fault`, `Rel.vmem_read_mis`,
  `Rel.vmem_write_mis`: the misaligned trap comes before any access). The ROM stays out (`FaultOK`'s
  second case asks for no memory at all).
- **G2's route, widened** (`Sail_Bridge/ISemSailTrap.lean`): the simulation with the memory predicate
  `accOKT` (`MemOK`, `DevOK` or `FaultOK`; `sailSimT`, both interfaces giving the same fault and Sail's
  state staying related to `RV32_Arch_Model`'s unchanged machine); a misaligned access needs nothing there,
  because the terms test the alignment and trap before the access. The per-kind theorems are
  generated by the bridge tactic with the trap lemmas (`sail_semOf_sound_mis`,
  `sail_semOf_sound_fault`; rows that cannot have the side condition are vacuous: a 1-byte access is
  never misaligned), with four controls that refuse a wrong pairing (misaligned LW against LH's term,
  SW against SH's; faulting LW against LB's term, SW against SB's). Then `exec_isemT` (under
  `ExecSideT`: `ExecSideD`, `MisSide` or `FaultSide`), `exec_mis`, `exec_fault`.
- **A step that traps** (`StepTrap`, `Sail_Bridge/Trap.lean`): no pending interrupt, `FetchOK`, the execute
  lemma, and `RV32_Arch_Model`'s `execute` returns a `Memory_Exception`. Both `try_step`s then run
  `handle_exception`, `tick_pc`, and do not count `minstret` (`arch_try_step_trap`, `try_step_trap`;
  the machine after the step `trapResult`).
- **The step's result, generalized.** The run theorems used a step only through `StepOK` (it retires)
  and its result `stepResult`. They now use only that `RV32_Arch_Model` and Sail agree on the step
  (`StepAgree`, `Sail_Bridge/Step.lean`), with the machine after the step `RV32_Arch_Model.try_step`'s own
  (`stepNext`): a `StepOK` step is one (`StepOK.agree`, `stepNext_of`), a `StepTrap` step another
  (`StepTrap.agree`). The run, engine and end-to-end theorems are proved once for that (`StepRunAny`,
  `StepEndAny`, `RunEndAny`: `arch_eq_sail_on_any`, ..., `lift_exit_eq_sail_to_end_any`); the `StepRun`
  forms are their instances, statements unchanged, as each earlier part did. The `…_any` proofs are the
  `…_run` proofs moved; the one on Sail's start state now steps the monad with `bind_of`
  (`Reset.lean`) instead of unfolding `EStateM.bind`, the others keep their M2.4 steps (`sail_simp` on
  an abstract state). Slice 3 (CSR and system instructions) and interrupts add more `StepAgree` steps
  without touching the run.
- **The class** (`Sail_Bridge/ClassIMT.lean`): `StepT` is a ClassI or M instruction whose load or store is
  `MemOK`, `DevOK`, `MisOK` or `FaultOK`, and it may retire or trap: a ClassI or M instruction's
  `execute` returns `Retire_Success` or a `Memory_Exception`, nothing else (`exec_result_classIM`);
  `StepT.agree` takes the retiring case through `StepOK`, the trapping one through `StepTrap`. A jump
  to a target with bit 1 set while C is off also traps and is covered (unreachable from the image's
  start: C is on there and no instruction of the class writes `misa`). `ClassIMTRun := RunOf StepTR`,
  `ClassIMTEnd := RunEndAny StepTR StepTE` (HTIF still running after each step; the last one sets
  `done`). Every device-class run from a related state is one (`ClassIMDRun.toClassIMTRun`,
  `ClassIMDEnd.toClassIMTEnd`), so `lift_eq_sail_to_end_from_image_classIMT` contains
  `lift_eq_sail_to_end_from_image_classIMD`; its statement is that theorem's with `ClassIMTEnd`:
  ```lean
  theorem lift_eq_sail_to_end_from_image_classIMT {name : String} {b : AnyEngine RefState}
      (hsel : selectEngine name = .ok b) (img : HDLProof.Run.Image) (tohost : Option Nat)
      (heven : img.entry % 2 = 0) (n : Nat) (hc : ClassIMTEnd n (archStart img tohost)) :
      ∃ a' i' s', Rel a' s' ∧ a'.htif.done = true ∧
        (∀ r, (startSeq img.entry tohost >>= fun _ => loop.while_0 (n + 1 + r) (0, 0))
            (startState img ramKiB) = .ok (i', 0) s') ∧
        (n + 1 ≤ 2 ^ 62 → (startSeq img.entry tohost >>= fun _ => loop ()) (startState img ramKiB) = .ok () s') ∧
        ∀ r, b.engine.view (b.engine.run (b.engine.load img tohost) (n + 2 + r)).1 =
            (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock a', 0) else (a', i' + 1)) ∧
          (b.engine.run (b.engine.load img tohost) (n + 2 + r)).2 = (.done, r + 1)
  ```
  (`Oracle.` prefixes dropped here), and `lift_exit_eq_sail_to_end_classIMT` states the verdict.
- **Cost:** `Trap` 14 s (most of it relating `RV32_Arch_Model`'s machine after each of the eight writes),
  `ISemSailTrap` 4.2 s, `Fault` 1.1 s, `ClassIMT` 0.7 s with lake on an unloaded machine; the bridge's
  gate has 346 lines, each with only the standard axioms.
- **Not covered here:** a program that handles its trap (a handler uses CSR instructions and returns
  with `mret`), and illegal instructions, ECALL and EBREAK as steps: since covered by M4's CSR and system
  instructions (`Sail_Bridge/ClassS.lean`, above); fetch faults and interrupts: since covered by M4's interrupts and
  fetch faults (`Sail_Bridge/ClassSI.lean`, above); compressed instructions; the ROM.

## Compressed instructions (milestone M4: C)

Before this slice `RV32_Arch_Model` decoded only the all-zero half-word (`C_ILLEGAL`) and stopped at every other
compressed instruction (`C_UNSUPPORTED`), and so did every engine. Now `RV32_Arch_Model` models C as Sail does, and
it is proved, kernel-only, from the decoder to the end-to-end theorem.
- **`RV32_Arch_Model`** (`RV32_Arch_Model/Types.lean`, `RV32_Arch_Model/Decode.lean`, `RV32_Arch_Model/Exec.lean`): Sail's 26 RV32 C constructors
  besides `C_ILLEGAL` (the RV64-only ones left out, as the RV64 base ones), its compressed decoder
  `ext_decode_compressed` (Sail's `encdec_compressed_backwards` with Zca on: Sail's `run_hart_active`
  executes a parcel only when Zca is on, `RV32_Arch_Model`'s too, so the Zca test stays there), its `execute_C_*`
  (each a call of a base `execute_*` on Sail's transformed fields; `expandC` names that base instruction
  and `execute_expandC` states `execute m c = execute m (expandC c)`), and the 16-bit step with
  `nextPC = pc + 2` (unchanged code). `C_UNSUPPORTED` and the `unsupported` stops are kept, unused:
  `try_step_ne_unsupported`, `driverStep_isSome` (`Fast_Arch_Proof/Frame.lean`).
- **The decoder** (`Sail_Bridge/DecodeCmp.lean`): `ext_decode_compressed_eq`, on all 2^16 parcels, under `Rel`:
  `RV32_Arch_Model`'s instruction when Zca is on, `C_ILLEGAL` when it is off; M2.4's method (split on the fields both
  decoders compare, evaluate both by one `simp` set); 6.4 s with lake.
- **`execute`** (`ISemTerms_Compressed.lean`, `Sail_Bridge/ExecCmp.lean`): G1, `execute_C_eq_isem` (the base row's `ISem`
  term, for every machine); G2, `sail_execute_expandC` (Sail's `execute` on a compressed instruction is its
  `execute` on the base instruction, for every state) and `sail_execute_C_isem`; `exec_C`, the execute lemma
  (M2.4's `ExecRel`), from `exec_classS` on the base instruction. `semOf` gets no row.
- **The step** (`Sail_Bridge/StepCmp.lean`): `Rel.fetchC` (one parcel from RAM), `run_hart_active_execC`, and
  the three results: retire (`try_step_C_of`), a trap with a value (`try_step_trapC`) or illegal with the
  parcel zero-extended as `mtval` (`try_step_illegalC`), each a step `RV32_Arch_Model` and Sail agree on; `StepC.agree`.
- **The class and the runs** (`Sail_Bridge/ClassSIC.lean`): `StepSIC := StepSI ∨ StepC`, `ClassSICRun`,
  `ClassSICEnd`, and the run, engine and end-to-end theorems, instances of the generic ones:
  `lift_eq_sail_to_end_from_image_classSIC`, `lift_exit_eq_sail_to_end_classSIC`, and the others of the table
  above. The oracle's `traps` self-test runs inside `ClassSICEnd` (read from its code, not checked by a
  program).
- **`Fast_Engine` and `generated`:** no fast path for C (milestone M5): a compressed parcel, and a 32-bit instruction at a pc
  that is not 4-aligned, go through the slow path, `RV32_Arch_Model`'s step. `Fast_Engine.footprint` (the bytes the slow path
  copies back) grew by C.SW and C.SWSP; `fastEngine_sound` and `generatedEngine_sound` keep their statements; no
  engine stops `unsupported` (`selectEngine_ne_unsupported`). The commit log has a line for each retired
  16-bit instruction (`formats/commit_log.md`).
- **Cost:** with lake, `DecodeCmp` 6.4 s, `ExecCmp` 0.5 s, `StepCmp` 6.1 s, `ClassSIC` 0.7 s; the bridge's
  gate has 603 lines, each with only the standard axioms.
- **Tested** (not run here: the full tier): rv32uc-p-rvc and rv32mi-p-ma_fetch on every engine and against
  Sail at every step, and their commit logs against Spike and sail_riscv_sim.
- **Not covered:** a compressed parcel fetched while C is off (an illegal instruction with no `execute`;
  `misa.C` is writable); a fetch from the ROM; a load or store to the ROM.

## The link to the RTL (milestone M3)

**M3a, the generic theorem** (`pass/ISA/Shared/LIFT/RTL.lean`), proved once for every spec, ISA
reference (profile), engine, design and observation map:
```lean
theorem LIFT.fast_rtl_streams (hEng : Eng.SoundWith R Inv) (img) (tohost) (hl : Inv (Eng.load img tohost))
    (hF : SpecFactsChecked sfF wfF DS spF) (M : EventMap Ref StateM Nat (List Int))
    (hP : (R.exec M (R.start img tohost)).Refines (specOf DS spF))
    (hD : RefMapChecked sf wf sfS wfS DI DS sp s0) (hfa : SameSpec spF sp)
    (hins : ∀ n, (ins n).toList.map BV.width = sp.inv.inW) (hg : ∀ n, GoodR DI sp (StateM.denote s0) ins n)
    (hstart : M.st (R.start img tohost) = alphaSt sp (refOut DI (StateM.denote s0) ins sp.R0))
    (hEP : (R.exec M (R.start img tohost)).Obeys (specOf DS spF) E)
    (hED : ImplObeysR DI sp (StateM.denote s0) ins E) :
    ∀ n m x, PrefixAgree ((Eng.exec M (Eng.load img tohost)).stream (specOf DS spF) x n)
      (implStreamR DI sp (StateM.denote s0) ins x m)
```
- The spec is a spec certificate `DS` (with the map `spF` its facts were checked on); `specOf DS spF`
  is its channel spec. The design's observation map is `sp` (`RefMapSpec`), of the same spec.
- `M` (`EventMap`) maps the reference's states to spec states and its steps to spec events;
  `R.exec M r` and `Eng.exec M s` are the runs as runs of the spec (a stopped run stutters).
- `hP` links LIFT to the spec, proved once per spec and profile, about the reference only
  (`IsaRef.exec_refines`: one obligation per step); the contract carries it to every engine
  (`IsaEngine.SoundWith.exec_eq`).
- `hD` is the only per-design fact: a refinement check (SAT, verified LRAT; `sym_refmap`), whose
  verdict is an F1 axiom outside LiveHD. `hF` is the spec's own check, once per spec.
- `hEP`, `hED`: one environment answers both (for a bus spec: loads read the last store to their
  address); `hstart`: they start in the same spec state.
- The proof is the generic composition lemma `refmap_compose_exec_any`
  (`pass/lean/tools/HDLProof/Check/RefMapExec.lean`) after `exec_eq`. `fast_rtl_prefix`,
  `fast_rtl_result`: with as many events on both sides, equal streams and equal results.
- Route 1: `LIFTRV32Sail.lift_rtl_streams`, for every engine `lift_run` selects.
- The toy instance (`pass/lean/tools/tests/fixtures/rtl_theorem_test/RTLTheoremTest.lean`) and its test (`pass/lean/tools/tests/rtl_theorem_test.sh`): a
  counter spec exported by lhd, a toy model proved to refine it in the kernel, a toy design that
  passes its check and a mutant that fails it, and `rtl_streams` applied to the emitted verdicts.

**M3c, instance B, the commit level, for any core with an RVFI port** (the generic parts done 2026-12-13; the
format: `../../formats/commit_level.md`):
- The spec is `LIFT.Commit.spec P ow` (`pass/ISA/Shared/LIFT/Commit.lean`): a profile emitting one commit
  record per instruction, three events (fetch, mem, wb), the load data an input. One per profile, not per
  core: a profile's `Sem`, from its own `decode`/`effect`. The record carries RVFI's fields of one
  retirement: the order (counted by the spec, `ow` bits; RVFI's is 64), pc, word, mode, ixl, intr, the
  registers read (rs1, rs2 and their values), the access, the load data, rd and its value, trap, halt and
  the next pc. The CSR fields (`rvfi_csr_*`) are not covered.
- The order is counted outside the profile: `View.cref` adds the count to any reference, `View.cengine` is
  its engine (`View.cengine_sound`), and a record that does not read the count is the reference's own
  (`View.cref_trace`, `View.cref_trace_recs`).
- `hP` and `hEP` once per profile, from one obligation per step; through the certificate, the generic
  `View.refinesC`, `View.obeysC`.
- Its certificate C_P is written by `certgen` (`pass/ISA/Shared/commit_cert/certgen.py`), with its translation
  validation and bit-vector model (`Circ.lean_model_files`, on `LIFT/CertBV.lean`); the profile's agreement
  proof finishes `C_P = the commit step`.
- Per core: an observation map from the RVFI signals to the three events, and one check. A core's profile at
  commit level, its certificate's proof, its map, verdict and theorem live in the core's repository.
- No instance in LiveHD: the toy instance left LiveHD (2026-12-13); a larger design will be added to the CI
  later.

**M3b, instance A, the bus level, a core through its own bus-level ISA spec** (the generic parts done
2026-12-11):

| step | what |
|---|---|
| R1-L0 | the core's RTL refinement verdicts as F1 axioms on DCERT4 certificates (in the core's repository) |
| R1-L1 | translation validation of the spec certificate: `F.correct : F e i st = interpretDesign DS e i st` (LiveHD's reifier) |
| R1-L2 | a readable Lean model of the spec, proved to refine it (the bit-vector scheme of `LIFT/CertBV.lean`) |
| R1-L3 | the core's profile proved to refine that model (`IsaRef.exec_refines`, one obligation per step) |
| R1-L4 | the generic composition lemma of M3a |
| R1-L5 | M3a's theorem at the spec and the profile, with the core's verdict (`LIFT.fast_rtl_streams`), over LIFT's own record (`IsaRef.exec_stream`) |
| R1-L6 | the profile is `RV32_Arch_Model` on the core's platform, the bridge on that platform (the platform as a parameter, `Sail_Bridge/StepFacts.lean`, `startSeqOn`), and with progress (`LIFT.fast_rtl_live`) |

LiveHD holds the generic parts: the profile and platform records, the engine interface, the bridge over any
platform and the facts about a step a run invariant needs, Sail's start on a caller's platform, the RTL link
and progress, the commit spec and the certificate scheme. A core's profile, its record function, its class,
its spec, its map and its theorems are its repository's.

## Speed steps (each proved against `RV32_Arch_Model` before it is used)

| step | what | proof | target |
|---|---|---|---|
| O0 | plain fetch, decode, execute; flat RAM | `Fast_Engine.step_view` | — |
| O1 | the state as loop arguments, unboxed words, profile folding | same | T0: ≥ 5 MIPS (M2) |
| O2 | a decode cache keyed by pc: an entry dropped by a store to its word, the whole cache by every slow step (FENCE.I, `misa` writes, traps, devices); the engine `cached` (M5b), since G4 the cache dispatch over any instruction code (`fast+cache`, `generated+cache`) | `Cache_Dispatch/Sound.lean` (`stepC_sim`, `run_eq`, for any code with the contract) | — |
| O3 | basic blocks over the decode cache, chained, the guards, the interrupt test (an mtime bound), the fuel test and the counters once per run of blocks; the engine `block` (M5c), since G4 the block dispatch over any instruction code (`fast+block`, `generated+block`) | `Block_Dispatch/Sound.lean` (`execBlock_sim`: a run of blocks is that many fast steps of the cache dispatch; `run_eq_cache`, for any code with the contract) | T1: ≥ 30 MIPS (M5) |
| O4 | superinstructions, if needed | one fusion lemma each | T2: Spike's speed |

M0's probe of the O1 shape already ran 145 to 206 MIPS (Spike: 239 to 324).

Measured on `lift_run` (M2.2, 2026-12-03; M0's four workloads of about 10^8 instructions, one
pinned CPU with an idle sibling, median of 5; `census/LIFT_speed.tsv`): 40 to 55 MIPS, against 132 to
190 for M0's v8 probe (which has a decode cache and no interrupts, clock or HTIF checks) and 221 to
299 for Spike. The gap to the probe is the per-step decode (no cache yet, O2) and the checks every
step makes (interrupts, the HTIF window, the clock tick).

The engine `cached` (O2, M5b), indicative only (a development machine, one pinned CPU, `lift_run
engine:<name>`, the median of 10 runs over 5 interleaved rounds; the server's census decides):

| MIPS | count | memcpy | crc | sort |
|---|---|---|---|---|
| `fast` | 200 | 160 | 185 | 147 |
| `cached` | 272 | 202 | 229 | 187 |
| `generated` | 211 | 165 | 195 | 148 |

`cached` is 1.23 to 1.36 times `fast` and 1.17 to 1.29 times `generated` there, 1.0 to 1.4 ns less per
instruction (M5a's profile of `fast` on the same machine put fetch plus decode and the HTIF test at
1.5 to 2.3 ns per instruction; the cache's lookup, two bounded array reads, gives part of it back).
On loops of one instruction kind: 1.12 (LW) to 1.63 (JAL) times `fast`.

The engine `block` (O3, M5c), indicative only (the same kind of run: a development machine, CPU 20
pinned, `lift_run engine:<name>`, the median of 10 runs over 5 interleaved rounds, 1-minute load 1.5
to 3.0; M0's v8 probe run in the same rounds):

| MIPS | count | memcpy | crc | sort |
|---|---|---|---|---|
| `fast` | 200 | 162 | 186 | 147 |
| `cached` | 271 | 202 | 226 | 186 |
| `generated` (before G3 speed fix 4) | 211 | 166 | 195 | 148 |
| `block` | 919 | 500 | 564 | 378 |
| M0's v8 probe | 710 | 455 | 464 | 385 |

`block` is 2.56 to 4.60 times `fast`, 2.04 to 3.40 times `cached`, and 0.98 to 1.30 times the v8 probe
(which has a flat memory and no interrupt, clock, HTIF or fault checks, and no proof). On loops of
one instruction kind (one binary running the four engines, load 1.0 to 1.5): 2.04 (JAL) to 3.91 (BEQ
not taken) times `fast`, 1.30 to 2.76 times `cached`. Per step, in x86 instructions (M5a's ptrace
counter, the difference of 100 and 200 turns of a loop of 10 instructions of one kind and 2 of loop
control; the block loop and its array writes, without the allocator's time-driven purging, which
adds about 13 to some traces): ALU steps 37 to 48 (v8: 59 to 72; `fast` 188 to 209), loads 93 (v8
93), stores 129 (v8 140), taken branches 52.5 and jumps 41.7 (v8 46.8 and 37.6). What remains
against v8 is in memory and control: a load or store is `Fast_Engine`'s paged access (the page's bound,
four bounded byte reads, for a store the page written back to the page table, an out-of-line
`lean_array_uset` of 17.5 instructions) behind its own `ramOK` test (alignment,
RAM, the HTIF window), where v8 indexes one flat byte array and tests only `tohost`; a taken branch
or jump pays the chaining's tests (`jumpOK`, the target's alignment and page, its slot) and the
budget. `sort`, mostly loads, stores and taken branches, is level with v8; the rest is ahead.

The knob engines (G4, with its speed recovery), indicative only (a development machine, CPU 20,
`lift_run`, 10 rounds of each workload with every engine twice per round in a rotating ABBA order, median
MIPS of 20 runs, load 1.3 before and 1.0 after; the engines at G4 from a build of the commit before the recovery and
the four before G4 from a build of M5c's commit, interleaved):

| engine | count | memcpy | crc | sort |
|---|---|---|---|---|
| `fast` | 199.0 | 160.2 | 185.2 | 147.5 |
| `fast` at G4 | 199.3 | 161.5 | 185.8 | 147.1 |
| `fast` before G4 | 200.6 | 159.2 | 185.7 | 147.6 |
| `generated` | 221.0 | 173.9 | 206.8 | 153.4 |
| `generated` at G4 | 220.4 | 174.0 | 207.2 | 153.6 |
| `generated` before G4 | 220.1 | 174.2 | 207.6 | 153.6 |
| `fast+cache` | 279.4 | 211.4 | 247.7 | 188.5 |
| `fast+cache` at G4 | 283.2 | 202.1 | 224.8 | 178.5 |
| `cached` before G4 | 269.9 | 200.2 | 225.1 | 185.6 |
| `generated+cache` | 339.9 | 246.1 | 260.4 | 202.8 |
| `generated+cache` at G4 | 326.0 | 242.0 | 260.8 | 205.7 |
| `fast+block` | 927.6 | 489.6 | 565.2 | 367.9 |
| `fast+block` at G4 | 915.2 | 477.9 | 566.6 | 357.8 |
| `block` before G4 | 911.7 | 490.0 | 566.7 | 374.7 |
| `generated+block` | 860.6 | 482.1 | 617.7 | 364.7 |
| `generated+block` at G4 | 860.3 | 472.5 | 621.3 | 359.3 |

`fast` and `generated` are unchanged (their loops are their own). The cache and block dispatches are
compiled for each code alone (no closure, the loop's only allocations its exits, as before G4). At G4 the
code's arms ended in the dispatch's shared ends of a step, where M5b's and M5c's arms for branches, jumps
and stores each had their own copy of `finC`: the C compiler then allocated registers worse along every
arm's path (on a run of blocks, 8 more x86 instructions per BEQ or ADD step), and `fast+cache` was
0.96 to 1.05 times M5b's engine, `fast+block` 0.95 to 1.00 times M5c's. Since the speed recovery the
dispatches pass some ends as partial applications of `@[inline]` functions, which the compiler expands
in each arm (the cache a branch's fall-through and a taken branch: `Cache_Dispatch.finNext`, `finJump`;
the block those of a fall-through, JAL/JALR and the stores: `Block_Dispatch.nextEnd`, `jumpWriteEnd`,
`storeEndAt`): `fast+cache` is 1.02 to 1.10 times M5b's engine, `fast+block`
0.98 to 1.02 times M5c's; the generated arms get the copies too, `generated+cache` 0.99 to 1.04 and
`generated+block` 0.99 to 1.02 times their speed at G4. The loop functions are large (6,000 to 13,000 lines
of C) and their speed moves by several percent with the layout GCC chooses: copies of the cache's store
and JAL/JALR ends, kept by M5b, measured 6 to 15% slower on `count`, which runs neither.

**The engine `arch`** (`RV32_Arch_Model` itself, the reference: Sail's semantics on `BitVec`s at every step, no fast
path). Until 2026-12-22 its memory was `RV32_Arch_Model`'s function of the writes, so a run took time quadratic in
its length. Since then the bytes each step stores go into a page table (`Arch_Engine/`), and a step takes about
the same time however long the run. Measured on the server (2026-12-22, `lift_run engine:arch max:N`, `lift_run`'s
own timer; one CPU of the idlest core pair, 7 interleaved rounds, the CI machine lock held; median; steps per
second are `minstret` over the timer; `census/LIFT_speed.tsv`, rows `lift_run_arch`):

| memcpy, `max:N` | 5,000 | 10,000 | 20,000 | 10^6 |
|---|---|---|---|---|
| before (LiveHD db3bbd22a9) | 9.31 s (537 steps/s) | 40.8 s (245) | 151.8 s (132) | about 4.4 days (extrapolated: 4 times per doubling) |
| after | 0.050 s (100,600 steps/s) | 0.092 s (108,400) | 0.187 s (107,200) | 8.74 s (114,400) |

| MIPS | count | memcpy | crc | sort |
|---|---|---|---|---|
| `arch`, `max:1000000` | 0.114 | 0.114 | 0.132 | 0.108 |
| `arch`, whole runs (about 10^8 steps each; 7 rounds, 2026-12-24) | 0.126 | 0.118 | 0.145 | 0.114 |

The whole runs (697 to 1206 s each, peak RSS 85 MB, each loop's exit code) step as fast as their first 10^6
steps: the time is linear in the run's length. They ran in 7 interleaved rounds, the same binary (LiveHD
a4a6b8320e), on a loaded host (load average 50 to 98); a run was dropped when its pinned CPU was shared, by the
drop rule of the timing tool (the CPU busy 5 points or more beyond the run's own share, or its sibling 50% busy or
more): one, crc's second (sibling 60% busy). The run-to-run spread is wide (count 0.108 to 0.128, sort 0.084 to
0.114), so the median is the number to read. A single round on 2026-12-22 gave 0.129, 0.128, 0.142 and 0.115.

The time of a step is now `RV32_Arch_Model`'s own: gdb samples of `count` land in its `BitVec` arithmetic (each
`BitVec.ofNat` computes `2^w` with GMP) and, for about a third of them, in the fold's second fetch and decode of
the step's instruction (`Fast_Engine.footprint`, which finds the bytes a store writes). Since 2026-12-24 the step
gives those bytes itself (`Arch_Engine.driverStepFP`), so the fold fetches and decodes nothing. Measured on the
server (2026-12-25, `lift_run engine:arch max:1000000`, before = LiveHD 3c27016d14 and after = LiveHD d5ebd2db83,
built alike, 7 interleaved rounds, the CI machine lock held, no run dropped; median; census rows `lift_run_arch`
of d5ebd2db83):

| MIPS, `max:1000000` | count | memcpy | crc | sort |
|---|---|---|---|---|
| before (the fold's second fetch and decode) | 0.112 | 0.103 | 0.128 | 0.100 |
| after (the step's own bytes) | 0.160 | 0.134 | 0.181 | 0.132 |
| after / before | 1.43 | 1.30 | 1.41 | 1.31 |

1.36 times as the geometric mean. gdb samples of `count` after the change (40 samples) land in the step's own
fetch (12), its decode (6), the instruction's `ISem` term (8), reading the registers into an array (3) and the rest
of the step (11: `minstret`, the clock); 15 of the 40 are in `BitVec.ofNat`'s `2^w` with GMP; none is in the fold.

RV64 has the same seven engines; their speed on M0's four loops built for RV64, measured with RV32's six knob
engines in the same rounds (2026-12-24, the CI's machine, 7 interleaved rounds, census `LIFT_speed.tsv`), is in
`README_RV64.md` ("Speed"): RV64's engines run at 0.37 to 0.87 times their RV32 counterparts (`fast` 56 to 66 MIPS,
`fast+block` 121 to 192, Spike 188 to 267; 0.35 to 0.78 before that day's loops folded to Bare translation, the TLB
fill's test and the register layout), and RV32's in the same rounds:

| MIPS, RV32, same rounds | count | memcpy | crc | sort |
|---|---|---|---|---|
| `fast` | 92.5 | 80.0 | 87.0 | 72.7 |
| `generated` | 100.0 | 82.6 | 94.5 | 76.4 |
| `fast+cache` | 130.9 | 100.6 | 118.6 | 89.6 |
| `generated+cache` | 95.4 | 81.5 | 89.1 | 72.0 |
| `fast+block` | 279.2 | 213.6 | 266.0 | 164.2 |
| `generated+block` | 312.5 | 224.3 | 310.6 | 167.4 |

(The machine was busy, load 44 to 64; RV32's `arch` was not in these rounds: it is timed on its own, above.)

## Milestones

| id | content | state |
|---|---|---|
| M0 | probes: Sail on Lean 4.36, proof cost, interpreter speed | done |
| M1 | the Sail intake and the oracle | done |
| M2 | RV32I proved: `RV32_Arch_Model`, `Fast_Engine`, `decode32_sail`, `fast_eq_sail_on ClassI`; riscv-tests against Spike and Sail; ≥ 5 MIPS | M2.1 done: `RV32_Arch_Model` runs, in lockstep with Sail (`lift_lockstep`). M2.2 done: `Fast_Engine` and `lift_run` run what `RV32_Arch_Model` runs, in lockstep with it; riscv-tests' commit logs equal Spike's and Sail's up to explained differences; 40 to 55 MIPS on M0's workloads. M2.3 done: `Fast_Engine` refines `RV32_Arch_Model`, every step, kernel-only (`Fast_Engine.step_view`, `Fast_Engine.runN_view`). M2.4 done: `RV32_Arch_Model` = Sail on ClassI (`LIFTRV32Sail/Sail_Bridge`, `arch_eq_sail_on_classI`). **M2 done:** `fast_eq_sail_on_classI` (`LIFTRV32Sail/Sail_Bridge/FastSail.lean`), M2.3 composed with M2.4, standard axioms only. **Follow-ups done:** the loader (`Fast_Arch_Proof/Loader.lean`: `pagesOf_ok`, `viewMem_pagesOf`) and the start (`Sail_Bridge/Reset.lean`, `Sail_Bridge/OracleStart.lean`: `startSeq_rel`, `oracle_start_rel`) proved; end to end from a program image, `lift_eq_sail_from_image` (`Sail_Bridge/EndToEnd.lean`) |
| M2.5 | one interface for the simulators (`IsaEngine`): the engines `fast` and `arch`, each one's contract, the Sail result once for every engine, `lift_run engine:<name>`, one lockstep harness over any two engines | done: `LIFT/Engine.lean`, `LIFTRV32Sail/Engine*.lean`, `engine_eq_sail_on_classI`; `fast` compiles to the same loop (MIPS unchanged) |
| M3a | the generic RTL theorem and its composition lemma; the toy fixture core | done: the theorem and the lemma proved (`LIFT/RTL.lean`, `HDLProof/Check/RefMapExec.lean`, `LIFTRV32Sail/RTL_Link.lean`); the toy instance proved (`pass/lean/tools/tests/fixtures/rtl_theorem_test/RTLTheoremTest.lean`) and its check, a mutant's failure and the composition of the verdicts tested (quick tier, `rtl_theorem_test`) |
| M3b | instance A: a core at the bus level through its own spec, R1-L0 to R1-L6 | the generic parts done (2026-12-11): the profile and platform records, the bridge over any platform, `Sail_Bridge/StepFacts.lean`, `startSeqOn`, `lift_lockstep image`, `LIFT/RTL.lean`, `LIFT/RTLLive.lean`; an instance is a core repository's |
| M3c | instance B: `CommitSpec`, its certificate, a core through RVFI | the generic parts done (2026-12-13): `LIFT/Commit.lean`, `certgen` with its translation validation and bit-vector model; no instance in LiveHD (a larger design for the CI later); a core's profile at commit level, its certificate's proof, its map and theorem are its repository's |
| M4 | RV32IMC: M, Zicsr, Zicntr, Zifencei, C, MRET, WFI, interrupts; the unconditional theorem | all its parts done (M, devices, traps, CSR and system instructions, interrupts and fetch faults, C); open: the unconditional theorem (the run theorems take the run's class as a hypothesis) and the ROM. M proved: its `execute` through `ISem` (G2, `exec_M`), and runs with M instructions from the step lemma to the end-to-end theorem (`Sail_Bridge/ClassIM.lean`, `lift_eq_sail_from_image_classIM`). Device accesses that succeed (LW, SW at the CLINT and HTIF) proved, and runs with them to the program's real end (HTIF's `done`, the exit code), from a program image (`Sail_Bridge/ClassIMD.lean`, `lift_eq_sail_to_end_from_image_classIMD`); the ROM not covered (`Rel` relates RAM only; Sail has no ROM byte). Traps in the step proved: Sail's trap entry (`handle_exception`) is `RV32_Arch_Model`'s, misaligned and faulting loads and stores, and runs whose steps may trap, to the program's end (`Sail_Bridge/Trap.lean`, `Sail_Bridge/ClassIMT.lean`, `lift_eq_sail_to_end_from_image_classIMT`). CSR and system instructions: their `execute` proved against Sail through `ISem` (`exec_sys`; Sail's CSR access check for every number, its reads, writes and legalizations, MRET's return: `Sail_Bridge/Csr.lean`), and as steps: runs of ClassS steps (with CSR accesses, ECALL, EBREAK, MRET, WFI, the fences and illegal instructions, besides traps and device accesses) from a program image to the program's end (`Sail_Bridge/ClassS.lean`, `lift_eq_sail_to_end_from_image_classS`). Interrupts and fetch faults: a step that takes a pending interrupt and a step whose fetch fails proved against Sail, and runs with them from a program image to the program's end (`Sail_Bridge/Interrupt.lean`, `Sail_Bridge/FetchFault.lean`, `Sail_Bridge/ClassSI.lean`, `lift_eq_sail_to_end_from_image_classSI`). C: `RV32_Arch_Model` decodes and executes the compressed instructions as Sail does, no engine stops at one, and they are proved against Sail from the decoder to runs from a program image to the program's end (`Sail_Bridge/DecodeCmp.lean`, `Sail_Bridge/ExecCmp.lean`, `Sail_Bridge/StepCmp.lean`, `Sail_Bridge/ClassSIC.lean`, `lift_eq_sail_to_end_from_image_classSIC`). Not covered: a compressed parcel fetched while C is off; the ROM |
| M5 | speed O2 and O3 | O2 done (M5b): the engine `cached`, `Fast_Engine` with a decode cache and HTIF's `done` tested only after slow steps, proved to run as `Fast_Engine` (`Cached_Engine/Sound.lean`, `cachedEngine_sound`); O3 done (M5c): the engine `block`, basic blocks over `cached`'s decode cache with the guards, the interrupt test, the fuel test and the counters once per run of blocks, proved to run as `cached` from every state, so as `Fast_Engine` (`Block_Engine/Sound.lean`, `blockEngine_sound`) |
| G4 | one engine composed of knobs (instruction code `fast`/`generated` × dispatch `step`/`cache`/`block`), each pass proved once, every combination by instantiation | the contract and its two instances, the step, cache and block dispatches over any code with it, the knob selector (`Instruction_Code/`, `Step_Dispatch/`, `Cache_Dispatch/`, `Block_Dispatch/`, `Engine_Knobs.lean`); the new engines `generated+cache` and `generated+block`. Speed recovery: the dispatches end a step in each arm again, as M5b's and M5c's engines (`fast+cache` 1.02 to 1.10 times M5b's on M0's workloads, `fast+block` 0.98 to 1.02 times M5c's; no statement changed). The speed passes (2026-12-12), each a `@[csimp]` theorem: reads with one bound check and the page borrowed, writes with one bound check, the cache entry in place, per-block fuel; together 1.16 times the binary before them on M0's workloads (geometric mean; `generated+cache` level at 1.00, the other engines 1.06 to 1.33). Since 2026-12-12, each proved: the register file's size in its type (1.14 times the binary before it on M0's workloads, geometric mean) and the engines folded to the profile's `misa` (1.01 times). Not done: register promotion |
| M6 | checkpoints, the paged-memory default, format documents | checkpoints done: `lift-ckpt v1` for the six knob engines, `restore (save m) = .ok m` proved (`Fast_Engine/Ckpt.lean`, `Fast_Arch_Proof/Ckpt.lean`), `lift_run ckpt-in:`/`ckpt-out:`, `engine_lockstep ckpt`. The paged memory has been the only memory of every fast engine since M2.2 (`Fast_Engine/Mem.lean`: 2^20 pages of 4 KiB, a page allocated at its first write), so it is the default with nothing to switch. The format documents current (`formats/commit_log.md`; `../../formats/isa_engine.md` with §6 and the server's census speeds). Not done: the long tier's weekly LIFT speed rows |

## What is here

| path | what | built by |
|---|---|---|
| `Sail/` | the reference: Sail RISC-V's RV32IMC model as executable Lean (`LeanRV32IMC`), its intake and patches (`Sail/README.md`, `Sail/INTAKE.md`) | lake |
| `LIFTRV32Sail/ISA_Profile.lean` | the profile record and route 1's profiles: `rv32imc`, `rv32i` (a core's own profile is a value of the record, in its repository) | `.build-proj.sh` |
| `LIFTRV32Sail/RV32_Arch_Model/` | `RV32_Arch_Model`, LIFT's model of RISC-V RV32IMC, read off Sail's model: Sail's RV32IMC configuration as plain functions over `BitVec`, `Nat` and `Bool`, one per Sail function with Sail's name and case structure (`Types`, `Machine`: the state, the configuration's constants, the reset; `Csr`, `Mem`: the platform, CLINT, HTIF and memory accesses; `Trap`, `Decode`, `Exec`, `Step`: `try_step` and the driver's clock). It imports no Sail. Since G5a `Exec` runs the generated terms (`ISemTerms.lean`) and `Exec_Hand` holds M2.1's hand-written bodies, the cross-check (`execute_hand`, `execute_eq_hand`). The compressed instructions are modelled since M4's C slice | `.build-proj.sh` (lake too, for the lockstep) |
| `LIFTRV32Sail/Fast_Engine/` | `Fast_Engine`, the simulator (`Mem`: memory in 4 KiB `ByteArray` pages, and its view as `LIFT.Mem`; `State`: the state, `view` as `RV32_Arch_Model`'s state and `ofArch` back; `Decode`: the fast path's decoder; `Step`: the fast path, the slow path through `RV32_Arch_Model.driverStep`, the run loop; `Log`: program loading and the commit log; `Lockstep`: `Fast_Engine` against `RV32_Arch_Model`, step by step). It imports no Sail | `.build-proj.sh`; natives by `build-opt.sh` |
| `LIFTRV32Sail/Fast_Arch_Proof/` | the proof that `Fast_Engine` refines `RV32_Arch_Model` (`ArchFast.lean`: `Fast_Engine.step_view`, `Fast_Engine.runN_view`, `Fast_Engine.loop_eq_runN`, `Fast_Engine.run_init`; `Loader.lean`: the loader, `pagesOf_ok`, `viewMem_pagesOf`, the image's memory `imageMem`, `Fast_Engine.run_load`; the other modules are lemmas, each with a header saying what it proves). Kernel-only | `.build-proj.sh` (about 1 minute) |
| `LIFTRV32Sail/Engine.lean` | the engines (M2.5): the reference `archRef` (`RV32_Arch_Model`'s driver loop) and its state `RefState`; `fastEngine` (`Fast_Engine`) and `archEngine` (`RV32_Arch_Model`, its state `ArchState`: the page table, the machine, the tick count; its view `archView`); `generatedEngine` (`generated`, G3); the selector `selectEngine` | `.build-proj.sh` |
| `LIFTRV32Sail/Arch_Engine/` | the engine `arch`'s step and page table: `Step.lean`, the driver step with the bytes of its store (`driverStepFP`: `RV32_Arch_Model.driverStep` in three parts, the first, `runHartFP`, also giving `storeBytes` of the instruction it decoded); `Pages.lean`, the table of the bytes written (4 KiB pages in a hash map), its memory over the image (`overlay`) and the fold of a step's bytes (`fold`); `Fold.lean`, the step with its bytes proved (`driverStepFP_fst`, `driverStepFP_frame`), the frame of each instruction table (`ISem.semOf_frame`, `ISem.semOfC_frame`), the table's memory after a write (`overlay_setByte`, `overlay_setBytes_map`) and the fold keeping the step's memory (`fold_mem`). Kernel-only, Sail-free | `.build-proj.sh` |
| `LIFTRV32Sail/EngineSound.lean` | each engine's contract (`fastEngine_sound`, `archEngine_sound`, in M2.3's form `fastEngine_run_view`, `archEngine_run_view`) and the selector's (`selectEngine_run`; with the loader proved, `selectEngine_loaded`, `selectEngine_run_image`, `archStart_image`). Kernel-only | `.build-proj.sh` |
| `LIFTRV32Sail/EngineLockstep.lean` | the lockstep harness over any two engines, its control, whole runs by each path, and the output lines every lockstep of the route prints | `.build-proj.sh` |
| `LIFTRV32Sail/RTL_Link.lean` | the RTL link for `lift_run`'s engines (M3a): `lift_rtl_streams`, `LIFT.fast_rtl_streams` for every engine the selector returns, the model's side on `RV32_Arch_Model`'s run | `.build-proj.sh` |
| `LIFTRV32Sail/ISemIface.lean` | `RV32_Arch_Model`'s machine as an `ISem` state (`archIface`), `archRun`, the lemmas about `RV32_Arch_Model`'s helpers the reifier rewrites with, and the reifier's configuration `archReify` (milestone G1) | `.build-proj.sh` |
| `LIFTRV32Sail/ISemTerms.lean` | GENERATED (G5a, `pass/ISA/Generator/gen_isem_terms.py`): the `ISem` terms of the 62 instruction kinds of G1's table (RV32I, M, and the CSR and system instructions) and of the 28 compressed kinds, read off Sail's own `execute` (`sem_<NAME>`, `sem_C_<NAME>`), and the dispatches `semOf`, `semOfC` with their rows (`semRows`, `semRowsC`, `sem_<NAME>.disp`). It imports no Sail; the bridge's build checks it against the reading. `archTable`, `semOf.sound`, `execute_eq_isem`, `sem_<NAME>.eq`, `archTable_sound` are in `RV32_Arch_Model/Exec.lean` since G5a | `.build-proj.sh` |
| `LIFTRV32Sail/ISemTerms_Compressed.lean` | G1 for the compressed instructions (M4: C): each one's term is its base instruction's row (`execute_C_eq_isem`) | `.build-proj.sh` |
| `LIFTRV32Sail/Generated_Engine/` | G3, `ISem` compiled to `Fast_Engine`'s machine words: `Iface.lean`, `Fast_Engine`'s state as the compiler's target (`fastIface`); `IfaceSound.lean`, its interface lemmas against `archIface` and the compiler's theorem on it (`fastIface_sound`, `compileRun_arch`); `Funs.lean`, the 46 RV32I and M kinds as functions generated by `isem_gen`, with their proofs (`gen_NAME`, `gen_NAME.eq`); `Step.lean`, the step and loops of the engine `generated`; `Sound.lean`, its step proved to be `RV32_Arch_Model`'s driver step on the view (`genStepF_spec`, `genStep_view`, `genLoop_eq`) | `.build-proj.sh` |
| `LIFTRV32Sail/Instruction_Code/` | G4, the instruction codes: `Code_Knob.lean`, the code knob and, by a match on it, the decoded instruction, the decoder, the arms in continuation style (`Hand_Arms.lean`, `Generated_Arms.lean`) and the code's step; `Contract.lean`, what every dispatch needs from a code; `Hand_Arms_Sound.lean`, `Generated_Arms_Sound.lean`, the two codes meet it | `.build-proj.sh` |
| `LIFTRV32Sail/Step_Dispatch/`, `Cache_Dispatch/`, `Block_Dispatch/` | G4, the dispatches over any code: fetch and decode every step; the decode cache (M5b); basic blocks over the cache (M5c); each `Step.lean` (`@[specialize code]` loops) and `Sound.lean` (proved once for any code with the contract) | `.build-proj.sh` |
| `LIFTRV32Sail/Cached_Engine/`, `Block_Engine/` | M5b's and M5c's engines as the cache and block dispatches' hand instances: `run`, `runStats` and their run theorems (`Cached_Engine.run_eq`, `Block_Engine.run_eq_cache`) by instantiation | `.build-proj.sh` |
| `LIFTRV32Sail/Fast_Engine/Ckpt.lean`, `LIFTRV32Sail/Fast_Arch_Proof/Ckpt.lean` | M6, checkpoints: `lift-ckpt v1` (`save`, `restore`) for the knob engines, and `restore_save`, `restore (save m) = .ok m` under `Fast_Engine`'s invariant | `.build-proj.sh` |
| `LIFTRV32Sail/Profile_Fold.lean` | the engines over the hand-written arms folded to the profile's `misa` (since 2026-12-13 those three only): the folded steps of the cache and block dispatches (`stepCFM`, `execBlockFM`; the step dispatch's is `Fast_Engine.stepFM`, of which `stepF` is the instance at `k.misa`) and loops (`loopFP`, `loopCP`, `loopBP`), each engine's run with the test of `misa` at the start (`runCP` and `runBP` take it for the hand-written arms only), and the `@[csimp]` theorems that make each engine's run that run (`run_eq_runFP`, `run_eq_runCP`, `run_eq_runBP`); imported by `Engine.lean` | `.build-proj.sh` |
| `LIFTRV32Sail/Engine_Knobs.lean` | G4, the knobs: `DispatchKnob`, `Knobs`, `Knobs.apply?`, `Knobs.parse`, `Knobs.name` | `.build-proj.sh` |
| `LIFTRV32Sail/Audit.lean` | the axiom gate lines of the route's own theorems (`Fast_Engine` refines `RV32_Arch_Model` and its main lemmas; the engines' contracts), and of `RV32_Arch_Model`'s entry points (`try_step`, `driverStep`, `tick_clock`, `ext_decode`, `init`), `Fast_Engine`'s (`step`, `runN`, `loop`, `init`) and the engines | `.build-proj.sh` |
| `sim/lift_run.lean` | `lift_run`, the simulator's driver: `engine:<spelling>` of the knobs (`fast`, the default; `generated`; `+cache`, `+block`) or `engine:arch` | `.build-proj.sh` (its imports); natives by `build-opt.sh` |
| `formats/commit_log.md` | the commit log of `lift_run` (Spike's `--log-commits` syntax), the same on every engine, and how it is compared with Spike's and Sail's | — |
| `../../formats/isa_engine.md` | the engine interface: fields, the selector, the contract and the theorems, the output formats, how to add an engine | — |
| `LIFTRV32Sail/SailAudit.lean` | the axiom gate lines of the Sail model's entry points (decoder, `execute`, `try_step`, `loop`, and `loop.while_0`, the fuel loop the backend emits for `loop`'s `while`) and of the oracle's start (`initMem`, `startState`, `startSeq`) | lake |
| `LIFTRV32Sail/Sail_Bridge/` | the bridge (M2.4): `RV32_Arch_Model` equal to Sail's model on ClassI, kernel-only (see "The bridge" below); the start (`Reset.lean`, `OracleStart.lean`) and the end-to-end theorem (`EndToEnd.lean`); the bridge through `ISem` (G2: `ISemSail.lean`, Sail's state as an `ISem` state and the simulation; `ISemSailReify.lean`, the bridge tactic's configuration for Sail; `ISemSailTerms.lean`, Sail's `execute` as each term and `RV32_Arch_Model` = Sail on the 46 kinds, M included, with the control); M in the step and run theorems (M4: `ClassIM.lean`); the device accesses and the program's end (M4: `Device.lean`, Sail's CLINT and HTIF code under `Rel`; `ISemSailDev.lean`, G2's route widened to the devices, with its control; `RunEnd.lean`, runs to HTIF's `done`; `ClassIMD.lean`, the class with devices and its theorems to the end); traps in the step (M4:
`Trap.lean`, Sail's trap entry under `Rel` and the step whose instruction traps; `Fault.lean`, the
misaligned and faulting loads and stores; `ISemSailTrap.lean`, G2's route widened to them, with its
control; `ClassIMT.lean`, the class with traps and its theorems to the end); the CSR and system
instructions (M4: `Csr.lean`, Sail's CSR access check, reads, writes and MRET under `Rel`;
`ISemSailSys.lean`, Sail's `execute` on each new kind as its term; `ClassS.lean`, these instructions as
steps, and the class with them, to the program's end); interrupts and fetch faults (M4:
`Interrupt.lean`, a step that takes a pending interrupt; `FetchFault.lean`, a step whose fetch fails;
`ClassSI.lean`, the class with them, to the program's end); the compressed instructions (M4: C:
`DecodeCmp.lean`, the compressed decoder on every parcel; `ExecCmp.lean`, their `execute` as the base
instruction's, G2 and `ExecRel`; `StepCmp.lean`, a step that runs one; `ClassSIC.lean`, the class with them,
to the program's end); the reading of Sail's own `execute` (G5a: `ISemSailReadCfg.lean`, its configuration and the equations it steps through Sail with; `ISemSailRead.lean`, the tables, which check the generated `ISemTerms.lean` and prove each reading, `sail_read.<NAME>`, `sail_semOf_read`, `sail_semOfC_read`); `gen_bridge.py` writes `Gen/Xregs.lean`, the 32-way register lemmas, from one template; `Audit.lean` is its axiom gate | lake |
| `LIFTRV32Sail/Sail_Oracle/` | `lift_oracle`: the Sail model as a test oracle on an ELF, and its self-test (`Start.lean`: its start memory, start state and start sequence, which the bridge's start theorem names, and `startSeqOn`, the start on a platform given by the caller; `Asm.lean`: RV32I, M and Zicsr encoders for programs assembled at test time; `Regs.lean`: generated by `Sail/intake/gen_regs.py`). `lift_lockstep` (`Lockstep.lean`): `RV32_Arch_Model` and the Sail model side by side, compared after every step (pc, x1..x31, the privilege, every CSR `RV32_Arch_Model` models, HTIF, the bytes each store wrote, and the Sail registers `RV32_Arch_Model` takes as constants); `lift_lockstep image`: raw images on a platform given on the command line; its programs (`Programs.lean`: directed self-tests and random programs from a seed) | lake |
| `pass/ISA/Shared/commit_cert/`, `pass/ISA/Shared/LIFT/CertBVAudit.lean` | the commit level's certificate writer (`certgen.py`, `write_dcert.lean`) and the gate of its bit-vector model's base lemmas (lake) | lake |
| `tests/commit_cert_test.sh` | the commit level's generic files (quick tier `--text-only`: certgen compiles, no sorry, native_decide, bv_decide, axiom or implemented_by in the commit level's Lean files; full tier: lake builds `LIFT.CertBVAudit`, every gate line standard) |
| `tests/` | `sail_oracle_test.sh` (full tier: build, gate, self-test); `oracle_riscv_tests.sh` with `oracle_riscv_tests.tsv` (full tier, `RISCV_TESTS`: 63 riscv-tests, expected verdict, steps, minstret); `lockstep_test.sh` (full tier: the lockstep's control, self-tests, 100 random programs, decoder sweep, a raw image on two platforms); `lockstep_riscv_tests.sh` (full tier, `RISCV_TESTS`: the lockstep on the same 63 riscv-tests); `fast_lockstep.lean` (`Fast_Engine` against `RV32_Arch_Model`, through the engine harness: self-tests, control, random programs, an ELF) with `fast_lockstep_test.sh` (quick tier: natives built, control, self-tests, 100 random programs, an SLT/SLTU mutant of `Fast_Engine` that must be caught); `engine_lockstep.lean` (any two engines: self-tests, control, random programs, whole runs, an ELF) with `engine_lockstep_test.sh` (quick tier: the control on both orders, the self-tests with `arch` under test, whole runs of 29 programs, the selector's refusal) and `engine_riscv_tests.sh` (full tier, `RISCV_TESTS`: `lift_run engine:arch` on the 63 riscv-tests, its commit logs against `engine:fast`'s, and `arch` against `fast` step by step); `fast_riscv_tests.sh` (full tier, `RISCV_TESTS`: `lift_run` and the lockstep on the 63 riscv-tests); `fast_diff_test.sh` with `commit_diff.py` (full tier, `RISCV_TESTS`, `SPIKE`, `SAIL_SIM`: commit logs against Spike's and sail_riscv_sim's); `sail_loop_test.sh` (full tier, `RISCV_TESTS`: Sail's generated loop, `lift_oracle loop:sail` and `loop:fuel`, against the oracle's step driver: the same verdict and `minstret`); `bridge_test.sh` (quick tier `--text-only`: `Gen/` is what `gen_bridge.py` makes, and no proof gap in the text; full tier: lake builds `LIFTRV32Sail.Sail_Bridge.Audit`, every gate line with only the standard axioms; since G2 that build includes the bridge through `ISem` and its control, `#isem_bridge_refuses`; since G5a the reading's check of the generated terms, and `ISemTerms.lean` is byte for byte what `gen_isem_terms.py` writes); `isem_random.lean` with `isem_test.sh` (quick tier, `lift_isem`: the 62 `ISem` terms against M2.1's hand-written bodies, `RV32_Arch_Model.execute_hand`, native, on 500 random machines each; `semOf`'s dispatch; six wrong pairs that must be caught; the 28 rows that can trap (or end otherwise than retiring) did; the proof step, `isem_prove`, refuses SLT against SLTU's term) | — |

## Run the oracle

```
bash Sail/intake/fetch_runtime.sh                     # once: lean-sail, the runtime
cd ../../../../formal/lean
lake build LIFTRV32Sail.SailAudit lift_oracle
.lake/build/bin/lift_oracle selftest
.lake/build/bin/lift_oracle $RISCV_TESTS/rv32ui-p-add  # prints PASS, steps, minstret, speed
```

## Run the lockstep (`RV32_Arch_Model` against Sail)

```
lake build lift_lockstep
.lake/build/bin/lift_lockstep selftest                 # directed programs: traps, interrupts, User mode, counters, HTIF
.lake/build/bin/lift_lockstep control                  # the harness reports perturbations of RV32_Arch_Model
.lake/build/bin/lift_lockstep random                   # 100 random programs, seeds 1..100, at most 2000 steps each
.lake/build/bin/lift_lockstep decode                   # RV32_Arch_Model's decoder against Sail's on 1.4 million words
.lake/build/bin/lift_lockstep $RISCV_TESTS/rv32ui-p-add
```

Each program prints `SAME`, `DIFF` (with the step, the instruction and the differing fields),
`UNSUPPORTED` (a step `RV32_Arch_Model` does not model: a compressed instruction before M4's C slice, none
since) or `ERROR` (Sail's model failed), in the format every lockstep of the route prints
(`pass/ISA/formats/isa_engine.md`). On the 63 riscv-tests of `tests/oracle_riscv_tests.tsv`, all must
run the same to their end, rv32uc-p-rvc and rv32mi-p-ma_fetch (which run compressed instructions)
included since M4's C slice.

## Run the simulator (`lift_run`)

```
cd ../../../../formal/lean
NO_DEFAULT_ROOTS=1 ROOT=$PWD/../../generated/lift_nat bash Futamura_Projection_Scripts/build-opt.sh \
  ../../pass/ISA/RISCV/Sail_Refined_Simulator/sim/lift_run.lean
X=../../generated/lift_nat/nat/lift_run
$X $RISCV_TESTS/rv32ui-p-add                       # rv32ui-p-add PASS steps=508 minstret=503 time_s=… mips=…
$X prog.elf max:1000000 stats                      # adds fast=… slow=… fast_pct=…: steps on each path
$X prog.elf log:commits:prog.log                   # the commit log (formats/commit_log.md)
$X prog.elf engine:arch                            # the same run on RV32_Arch_Model itself (slow); the same line, the same log
$X prog.elf engine:fast+block                      # basic blocks over the decode cache, the fastest
$X prog.elf engine:fast+block max:5000 ckpt-out:p.ckpt   # stop after 5000 steps, save (lift-ckpt v1)
$X prog.elf engine:generated ckpt-in:p.ckpt        # go on from the checkpoint, on another engine
```

- `engine:<spelling>` chooses the engine: `arch`, or the knobs (`fast`, the default; `generated`; with
  `+cache` or `+block`). Every engine prints the same line and the same commit log; with `stats`, each
  prints its own counters (`arch=… arch_pct=…`).
- `ckpt-out:<file>` saves the state at the end of the run, `ckpt-in:<file>` starts from a saved state
  (`lift-ckpt v1`, `../../formats/isa_engine.md` §6); the six knob engines share the format, `arch` has none.

- The start is `lift_oracle`'s: the ELF's segments, the pc at its entry, HTIF at its `tohost`
  symbol, Sail's reset. The loop is the oracle's: a step, and the clock every second step.
- It stops when HTIF reports the end, or after `max` steps (default 10^10). (`UNSUPPORTED`, a step
  `RV32_Arch_Model` does not model, was a compressed instruction before M4's C slice; `RV32_Arch_Model` never stops since.)
- On the 63 riscv-tests of `tests/oracle_riscv_tests.tsv` it gives the table's verdict, steps and
  minstret, rv32uc-p-rvc and rv32mi-p-ma_fetch included since M4's C slice.

### How `Fast_Engine` is built

- **State.** pc, the registers (`Regs`, a `Vector UInt32 33`: x0..x31 with entry 0 always 0, and
  `RV32_Arch_Model`'s stored x0 in entry 32; a register number is a `Reg`, a `UInt32` below 32 with its proof,
  so a read or write is one array access with no bound check), the pages, `minstret`, `mcycle`, `mtime`, `mip`, Sail's
  `minstret_increment` and the driver's tick count change on the fast path; every other CSR, the
  privilege and the HTIF device sit in a record `K` the fast path only reads. The run loop takes
  these fields as its arguments, so a step of the fast path is a jump back to the loop's start,
  with no allocation.
- **Memory.** 2^20 pages of 4 KiB cover the 32-bit space; a page never written is empty and reads
  as zeros. Only RAM is read and written on the fast path; ROM, the CLINT and HTIF go through the
  slow path. `viewMem` is the pages as `RV32_Arch_Model`'s memory.
- **The fast path** runs an instruction when no interrupt can be taken, the pc is 4-aligned in
  RAM outside the HTIF window, `fastDecode` knows it (RV32I without SYSTEM, M, FENCE), and it
  cannot trap (aligned RAM accesses outside the HTIF window; jumps to 4-aligned targets or C on). The compiled
  engines read C and M from the profile's `misa`, folded into their code, while the state's `misa` is the
  profile's (`Profile_Fold.lean`; a `misa` write sends the run to the general loop).
  Then `minstret` and, every second step, the clock tick, as `RV32_Arch_Model` does them.
- **The slow path** is everything else: `view` to `RV32_Arch_Model`'s state, `RV32_Arch_Model.driverStep`, and back
  (`ofArch`). `RV32_Arch_Model`'s memory is a function, so the pages are updated only at the bytes of the
  instruction's store (`footprint`); the proofs show that nothing else changes.
- **No decode cache in `Fast_Engine`.** Each step decodes its word (speed step O1). The cache (O2) is a
  separate dispatch, `fast+cache` (`Cache_Dispatch/Step.lean`, milestone M5b), proved to run as `Fast_Engine`; basic
  blocks (O3) are another, `fast+block` (`Block_Dispatch/Step.lean`, milestone M5c), proved to run as `fast+cache`.

## Trust base of this route

- Proved in the kernel, with `propext`, `Classical.choice` and `Quot.sound` only: `Fast_Engine` equals
  `RV32_Arch_Model` at every step (M2.3); `RV32_Arch_Model` equals Sail's model on ClassI steps (M2.4); so `Fast_Engine` equals
  Sail's model on ClassI runs (M2, `fast_eq_sail_on_classI`); and so does every engine with the
  contract (M2.5, `engine_eq_sail_on_classI`). The same holds on runs of ClassI and M steps (M4,
  `engine_eq_sail_on_classIM`, `lift_eq_sail_from_image_classIM`). The loader (`pagesOf_ok`, `viewMem_pagesOf`) and the
  start (`startSeq_rel`, `oracle_start_rel`) are proved too, so the result holds from a program
  image (`lift_eq_sail_from_image`): `lift_run`'s run and Sail's start sequence followed by its loop.
  Not everything from `Fast_Engine` to Sail is proved yet: see "What is proved, and what is not" above.
- What that end-to-end theorem still assumes, besides the trust base below: the image's entry is
  even; the run is ClassI (`ClassIRun`), or ClassI and M for the `_classIM` form (`ClassIMRun`);
  Sail starts from the oracle's start state with the whole RAM filled (`fill:2097152`), while the
  oracle fills 64 KiB by default (the same state on every byte it has; that a run reading only those
  bytes is the same run is tested, not proved); and, for Sail's `loop` itself, `n ≤ 2 ^ 62`.
- The theorems speak of Sail's own generated loop. LiveHD's patch 0002 of Sail's Lean backend emits
  every `while` without a termination measure as a total loop with fuel (`loop.while_0`), and
  `Sail_Bridge/Loop.lean` proves that `loop` starts with `n` iterations of it. The one difference from
  Sail's `while`: the Lean `loop` stops after `2 ^ 62` iterations. `tests/sail_loop_test.sh` runs
  `loop` and `loop.while_0` on the 63 riscv-tests against the oracle's step driver (full tier,
  `lift_sail_loop`).
- Tested, not proved: Sail's translation of the RISC-V spec into Lean, by Sail's Lean backend with
  LiveHD's two patches. The oracle's runs against Spike and Sail's C emulator test it.
- Trusted: Lean's kernel, its compiler and runtime (and `clang`) for the native simulators.
- For the RTL link: each design's refinement verdict (an F1 axiom), the memory hypothesis, and the
  RTL → certificate front end.
