# LIFT's ISA-independent modules (prefix `LIFT`)

What every ISA's simulators share. Nothing here knows about RISC-V.

## What is here

| module | what |
|---|---|
| `LIFT/Mem.lean` | byte-addressed memory as the reference models see it |
| `LIFT/Engine.lean` | the engine interface, `IsaEngine`: one interface for an ISA's simulators, its contract, the selector |
| `LIFT/Engine_Core_Instance.lean` | an ISA engine as a core engine (`Sim.Engine_Core`), one step at a time, and its contract as the core's (apart from `Engine.lean`, so `lift_run` does not import the core) |
| `LIFT/ISem.lean` | `ISem`, the instruction-semantics IR: expressions, statements, their meaning on any state with an interface, tables of instructions |
| `LIFT/ISemOps.lean` | Sail's spellings of `ISem`'s operators (a bit test, compares on `Int`, an alignment test, the arithmetic shift, products on `Int`), one lemma each |
| `LIFT/ISemReify.lean` | the reifier: `isem_reify` and `isem_table` read a reference model's instructions into `ISem` terms, with their proofs |
| `LIFT/ISemSim.lean` | the simulation theorem, once for every term: under a simulation between two interfaces, a term gives the same outcome and related states on both (`Stmt.run_sim`, milestone G2) |
| `LIFT/ISemBridge.lean` | the reifier's proof for a second model: `isem_bridge` proves a second model's step equal to a term under hypotheses; `isem_unfold`; the control `#isem_bridge_refuses` (milestone G2) |
| `LIFT/ISemCompile.lean` | the compiler from terms to machine-word code over a target interface (`FIface`), and its theorem, once for every term (`compileRun_sound`, milestone G3); the code in continuation style and its meaning (`compileRunK_eq`) |
| `LIFT/ISemGen.lean` | the specializer `isem_gen`: emits one plain function per term, the compiler's code with the term fixed, and its proof by `rfl` (milestone G3) |
| `LIFT/RTL.lean` | the RTL link (milestone M3a): an ISA reference's runs as runs of a channel spec (`EventMap`, `IsaRef.exec`, `IsaEngine.exec`), and `fast_rtl_streams`: an engine's streams equal a design's that passes its refinement-map check, once for every spec, reference, engine, design and map |
| `LIFT/Commit.lean` | the commit level (milestone M3c, instance B of the RTL link): a profile's commit spec `LIFT.Commit.spec P ow` (one channel, three events per instruction: fetch, mem, wb; the record carries RVFI's fields, the CSR fields of the CSRs a profile reports among them (`Csr`, `Sem.csr`, `nc` per profile; none when `nc = 0`), the order counted by the spec), a reference with a count of its retirements (`View.cref`, `View.cengine`), its run refining the spec and its stream (`View`), the certificate's words (`Obs.ints`), the memory hypothesis (`MemIf`, `envMem`), and the same through a certificate of the spec (`View.refinesC`, `streamC`, `obeysC`); the format: `../formats/commit_level.md` |
| `LIFT/CertBVDefs.lean`, `LIFT/CertBV.lean`, `LIFT/CertBVAudit.lean` | a generated certificate's bit-vector model: `orAll`, `andAll` (Mathlib-free), and the base lemmas a generated model's proof uses (`CertBV`, lake, Mathlib), and their gate (`CertBVAudit`, lake: `RISCV/Sail_Refined_Simulator/tests/commit_cert_test.sh` builds it) |
| `commit_cert/certgen.py`, `commit_cert/write_dcert.lean` | `certgen`, the writer of commit-level certificates (a circuit described in Python, written as a Lean literal, `.dcert` and `_io.json`; through `Circ.lean_model_files`, a certificate's translation validation and bit-vector model) |
| `LIFT/Audit.lean` | the axiom gate lines of this prefix's theorems |

- `LIFT.Mem` is a function from a byte address (`Nat`) to a byte (`BitVec 8`).
- `Mem.write m a b` writes one byte.
- `Mem.write_same`: reading the written address gives the written byte.
- `Mem.write_other`: reading any other address gives the old byte.

Every memory proof starts from these two lemmas. A fast simulator keeps memory differently
(`ByteArray` pages) and is related to `LIFT.Mem` by a view function.

## The engine interface (`LIFT/Engine.lean`)

An ISA has several simulators: a reference model, a fast interpreter, later others. Each is an
engine, `IsaEngine Ref σ`, with its own state `σ` and a view to the ISA's reference state `Ref`.
The format, the theorems and how to add an engine: `../formats/isa_engine.md`.

- **Fields:** `name`; `load` (a program image and the exit device's address); `run s n` (the state,
  why it stopped: `Stop.done`, `unsupported` or `fuel`, and the steps left); `runStats` (the same run
  with the engine's counters); `view`; `commitLine`; `save?` and `restore?` (checkpoints, optional).
- **The reference** `IsaRef`: a start state, a step and an end test; its loop is `runByStep`.
- **The contract** `IsaEngine.SoundWith E R Inv`: the loaded state stands for the reference's start;
  from a state with `Inv`, `run s n` keeps `Inv` and is `n` steps of the reference's loop on the
  view; the counting run is the run; a restored checkpoint stands for the saved state.
- **Theorems** (kernel-only, gated in `Audit.lean`): `runByStep_view` (a run of a step that commutes
  with `view` is the reference's run), `IsaEngine.ofStep_sound` (an engine made of a step has the
  contract), `SoundWith.run_load`, `SoundWith.agree` (two engines with the contract, loaded from
  the same image, run to the same state), `select_mem`.
- **The kit:** `IsaEngine.ofStep` (an engine from a step), `IsaEngine.logRun` (the commit log on
  any engine), `select` (an engine by name).
- **The core engine** (sim/ reorganization, Phase 6b): every engine is also a core engine
  (`LIFT/Engine_Core_Instance.lean`: `IsaEngine.toEngineCore`, `Sim.Engine_Core`,
  `formal/lean/LeanSemanticPrimitives/Sim/Engine_Core.lean`,
  the structure the RTL routes' engines map into too), one step (`run s 1`) at a time; the contract
  gives the core's, with exact stops (`IsaEngine.SoundWith.toEngineCore`, `SoundWith.halts_as`), so
  the core's theorems and its one lockstep harness (`Sim/Engine_Lockstep.lean`) apply to every engine.

What follows from the contract is proved once per ISA, not per engine. RISC-V route 1: every engine
with the contract equals Sail's model on ClassI runs (`LIFTRV32Sail.Sail_Bridge.engine_eq_sail_on_classI`),
on runs of ClassI and M steps (`LIFTRV32Sail.Sail_Bridge.engine_eq_sail_on_classIM`), on runs with the
device accesses that succeed, to the program's end, where it stops with `.done` as Sail's loop stops
(`LIFTRV32Sail.Sail_Bridge.engine_eq_sail_to_end_classIMD`), and on runs whose steps may trap (misaligned or
faulting loads and stores, entering the trap handler as Sail does), to the program's end
(`LIFTRV32Sail.Sail_Bridge.engine_eq_sail_to_end_classIMT`), and on runs with the CSR and system instructions
(CSR accesses, ECALL, EBREAK, MRET, WFI, the fences, illegal instructions), to the program's end
(`LIFTRV32Sail.Sail_Bridge.engine_eq_sail_to_end_classS`), and on runs with interrupts and fetch faults, to the
program's end (`LIFTRV32Sail.Sail_Bridge.engine_eq_sail_to_end_classSI`).

## `ISem`: what one instruction does (`LIFT/ISem.lean`, milestone G1)

An IR in which each instruction of an ISA is a term, so that one compiler and one set of proofs
serve every instruction (the design and the next milestones: `../Generator/README.md`).

- **Expressions** (`Expr S Γ t`): bit vectors of any width and Booleans, over the state before the
  instruction (`pc`, the fall-through pc `npc`, `reg r`, `csr c`), the instruction's fields and the
  values of earlier loads (typed variables), and constants. The operators of RV32I and M.
- **Statements** (`Stmt S C Γ`): write a register, set the next pc, write a CSR, branch, load or
  store `n` bytes (a fault traps with the fault and the address), retire, trap with a cause and a
  value.
- **The system part** (milestone M4, CSR and system instructions): the privilege and the CSR access
  check as expressions; a CSR read and write at a computed number (`rdcsr` binds the value; both only
  where the check passes, `Stmt.AccessOK`); the return from a trap handler (`xret`, binds the pc);
  the outcomes `illegal`, `wait`, and a trap with no value (`trapAt`).
- **Meaning:** `Expr.eval`, `Stmt.exec`, `Stmt.run` on any state `σ` with an interface
  (`Iface S C σ`: pc, fall-through pc and its update, registers, memory, CSRs, the privilege, the CSR
  access check, the trap return). Expressions read the state before the instruction; effects change
  the state.
- **Tables:** `Inst` (a term with its fields' values) and `Entry` (a row: a name, a term, how the
  fields make the model's instruction, and the proof that the model's step is the term).
- **Theorems** (gated in `Audit.lean`): `Env.get_cons_here`, `Env.get_cons_there`, `Stmt.run_eq`,
  `Stmt.exec_noTrap` (a term with no trap, load or store retires), and the operator lemmas of
  `ISemOps.lean`.

**The reifier** (`LIFT/ISemReify.lean`): `isem_table cfg table semOf : f where | NAME (x : T) … =>
instr …` reads `f s instr` for each row: it simplifies the model's definition, splits its branches,
replaces each memory call by its success value, and reads the rest into an `ISem` term
(`sem_NAME`). It then proves `f s instr = run sem_NAME env s` (`sem_NAME.eq`): both sides are
simplified, every branch and memory result is split, and each case closes by reflexivity. It adds
the table (each row with its proof), `semOf` (the term of an instruction, if it has a row) and
`semOf.sound`. The program is not trusted: Lean checks every proof. An ISA describes its model to
the reifier in a `Config` (its widths and types, interface, run function, simp set, the names of its
state functions). RISC-V route 1's: `LIFTRV32Sail/ISemIface.lean`, `LIFTRV32Sail/ISemTerms.lean`.

## The bridge to a second model (milestone G2)

**The simulation** (`LIFT/ISemSim.lean`). Two interfaces `I₁ : Iface S C σ₁`, `I₂ : Iface S C σ₂` and
a relation `R` form a simulation (`Sim`) when, under `R`, the pc, fall-through pc and register reads
agree, CSR reads agree for the numbers `rdC` accepts, the pc and register writes keep `R`, CSR
writes keep it for the numbers `wrC` accepts, and memory reads agree and writes keep `R` (with the
same fault) where `ok` accepts the access. Then, by induction on `Stmt` and `Expr`:
- `Expr.eval_sim`: an expression that reads only accepted CSRs has the same value on related states;
- `Stmt.exec_sim`, `Stmt.run_sim`: a term that reads and writes only accepted CSRs (`Stmt.csrsIn`,
  syntactic) and whose every access on `I₁` is accepted (`Stmt.AccessOK`, following `I₁`'s run)
  gives the same outcome on both and related final states.

An instance proves one lemma per operation, never one per instruction. RISC-V route 1's is
`RV32_Arch_Model`'s machine and Sail's state under `Rel` (`LIFTRV32Sail.Sail_Bridge.sailSim`).

**The bridge tactic** (`LIFT/ISemBridge.lean`). `isem_bridge cfg` is the reifier's proof procedure
for a second model: on `model s instr = run t env s`, with hypotheses in context, it simplifies both
sides with one set, splits every `if`, case-splits every remaining memory call and closes each case
by reflexivity. Its configuration (`BridgeConfig`, extending the reifier's `Config`) adds the
definitions to unfold in the hypotheses and the lemmas to apply to them (a primitive action's value
and state under the relation), whose instances become rewrite rules. The term is not read again: the
bridge only proves, and the kernel checks each proof. `#isem_bridge_refuses cfg goal` is its
control: it fails the build if the tactic proves a wrong pairing. RISC-V route 1 uses it for Sail's
`execute` against `RV32_Arch_Model`'s 46 terms (`LIFTRV32Sail/Sail_Bridge/ISemSailTerms.lean`).

## The compiler to machine-word code (milestone G3)

`LIFT/ISemCompile.lean`. A value of width `w` is a `Word w`: a `UInt32` up to 32 bits, a `UInt64` up to
64, a `BitVec` above; a word stands for its low `w` bits (`WK.abs`). Each operator is one function, the
machine operation where it is exact and the `BitVec` one otherwise, with one lemma (`WK.*_abs`). The
mixed-width operators have machine forms within a kind and between `UInt32` and `UInt64` (sign and zero
extension, extraction, a bit test, a shift by a 5-bit amount at 32 bits and by a 6-bit one at 64), and the
64-bit signed compare, arithmetic shift and high products have their own (`W64`; the high products from the
four products of the 32-bit halves), each proved by its lemma (`W64.*_eq`): a term over 64-bit registers
with fields of up to 32 bits compiles to `UInt32` and `UInt64` operations only. A
target is an `FIface S C χ τ`: a context `χ` (the state before the instruction) and a state `τ`, read
and changed in machine words, its memory accesses allowed to decline. A target may also make a CSR
write that a term names by a literal number (`FIface.wrCsr`, none by default): an ISA keeps effects
`ISem` has no statement for at CSR numbers no instruction reaches (RV64: a translation's TLB fill before
a read), and a target that can make such an effect in machine words names it there; the write may
decline too. `compileS t` is the code of a term (`none` for a constructor not compiled); `compileRun_sound`: under the target's interface lemmas
(`FIface.Sound F I V Ok`), when the code returns an outcome and a state, the term run on the view `V`
gives the same outcome and the view of that state. `compileK t` is the same code in continuation
style: each branch ends in a continuation, `k o s'` for the outcome and the state after or `kf ()`
where an access declines, so a caller that inlines it builds no outcome or state where the branches
join; `compileRunK_eq` (from `compileK_eq`, by induction on `Stmt`): it is the direct code with its
continuations. The fields' forms (`FForm`): what the engine promises about each field's word (`sext`:
the field sign-extended; `shl v`: the field shifted up by `v`, zeros below); `sext 32` of a `sext` field
is the word itself, and a `shl v` field's concatenation with `v` low bits is the word or-ed with them;
the theorems take the promise as a hypothesis (`env.Holds fm`) and give the term the fields' values
through their forms (`env.absF fm`).

`LIFT/ISemGen.lean`: `isem_gen F forms P unfolding <helpers> for <terms>` specializes the compiler on each
closed term (partial evaluation with the unfolding restricted to the compiler, `F` and the helpers)
and emits `gen_NAME` in continuation style with `gen_NAME.eq : gen_NAME … k kf = compileRunK F ρ
fm sem_NAME … k kf` (`fm`: the policy `P` on the term's fields' sorts), proved by `rfl`. Closed `UInt32`
and `UInt64` values become literals (the kernel checks them through the `rfl` proof).

## Next

| item | for |
|---|---|
| events of a real ISA: a bus request, a commit (an `EventMap` per spec: M3b, M3c) | the traces both routes emit, compared with the RTL's |
| memory as `ByteArray` pages, with a view to `LIFT.Mem` and its lemmas | every `Fast_Engine` simulator |
| program loading on top of `HDLProof.Run.Image` (ELF, `.bin`, `.hex`) | every driver |
| checkpoints (`lift-ckpt v1`, behind the engine's `save?` and `restore?`) | every driver |
| trace and commit-log formats | differential runs against Spike and Sail's C emulator |

Each comes when the first route needs it (milestone M2 or later).
