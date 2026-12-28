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
| `LIFT/Desc/*.lean` | the ISA description format, version 0: ISem+ and its embedding of `ISem`, the seven parts and extension modules, the well-formedness check, the meaning (the reference simulator), the text form, the composition theorem (section below) |
| `LIFT/Desc/Fixture/Toy.lean` | a fixture: the toy ISA, a toy extension module, a clashing module and test programs, with their kernel checks |
| `sim/isa_ref_run.lean` | the reference simulator's driver: a description and modules as text, a program, the commit log |
| `tests/isa_desc_selftest.{sh,lean}`, `tests/fixtures/isa_desc/` | the format's self-test (quick tier): the fixtures as text, the refusals by fault name, the known traces |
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

## The ISA description format (`LIFT/Desc/`, version 0)

One deep Lean term describes an ISA (`IsaDesc`, `LIFT/Desc/Parts.lean`). Its meaning is a step
function that runs as the reference simulator. The format's text form: `../formats/isa_desc.md`.

| module | what |
|---|---|
| `Desc/IR.lean` | ISem+, the semantics IR: named state elements, register files and effects; helpers and configuration entries by name; loads and stores with an address space and an access type (read, write, read-modify-write, fetch), a load returning a new state; the meaning on any state with an interface (`PIface`); the names a term uses (`refs`); the type check (`PExpr.ty?`, `PStmt.wt`) |
| `Desc/Embed.lean` | `ISem` embedded in ISem+ (`embedE`, `embedS`; `ISem`'s interface as an ISem+ one, `ofIface`) |
| `Desc/Parts.lean` | the seven parts as Lean types (configuration, state, decode, semantics, control, platform, hints), `IsaDesc`, extension modules (`Module`) and the composition rule (`compose`) |
| `Desc/WF.lean` | the well-formedness check with a named fault per failed check (`IsaDesc.faults`, `IsaDesc.WF`), a module's clashes (`Module.faults`), `composeChecked` |
| `Desc/Meaning.lean` | the machine state (`MState`), the reference interface (`refIface`), fetch, decode, the step (`IsaDesc.step`), runs (`IsaDesc.run`), the commit log and the trace, the description as an engine (`IsaDesc.engine`) |
| `Desc/Text.lean` | the text form: S-expressions, `IsaDesc.render`/`parse`, `Module.render`/`parse` |
| `Desc/Compose.lean` | the composition theorem (`compose_step`, `compose_run`) and what it rests on |
| `Desc/Fixture/Toy.lean` | a fixture (not an ISA anyone runs): the toy ISA, its extension `MAC`, a clashing module, ten programs |

- **ISem+ terms are first-order data.** A term is plain syntax, not a Lean-typed term as in `ISem`:
  a description is data that the text form carries, that `compose` merges, and that a decidable check
  accepts or refuses. The type check is one of the checks. Values are `Val` (a bit vector of a width, or
  a Boolean). A term of the wrong sort reads a default value; a well-typed term never meets one (not
  proved, see below).
- **`ISem` stays as it is.** The compiler and the RISC-V code still use `ISem`. ISem+ is a new IR
  with a proved embedding, so `ISem` terms keep their meaning (`embedS_exec`) and pass ISem+'s type
  check (`embedS_wt`); `ISem`'s one register file, CSRs, memory, privilege, CSR check and trap return
  are the names `x`, `csr`, `mem`, `priv`, `csrOK` and `xret`.
- **The step** (`IsaDesc.step`): the interrupt hooks in order (the first whose condition holds makes its
  updates and takes its trap at the pc), fetch (the first parcel, the length rule, the whole
  instruction, little-endian parcels, from RAM), decode (an illegal encoding or no pattern takes the
  illegal-instruction trap; otherwise the matching pattern of highest priority), execute (the kind's
  body), commit (sequential: the pc the body set or the fall-through pc; a trap enters the handler:
  the control part's updates, then the pc at its vector). Trap return is a named effect.
- **The platform**: RAM, the program-exit device (a write ends the program with its value) and a
  counter (a read returns its count and adds one: a read that changes the state). An access no region
  takes, or one its device refuses, traps with the cause the control part names for its access type.
- **Lists of records, typed entries.** Instruction kinds, patterns and every other declaration are
  lists of records, never one Lean constructor each, so the runtime's limit on an inductive type's
  data constructors (244 on the pinned toolchain) never bounds a description. A literal list in a
  description, hand-written or generated, types each entry (`(… : Kind)`), and a module that
  elaborates a large description sets `maxHeartbeats` explicitly: a literal list whose entries carry
  no type grows fast to elaborate with its length (the fixture and the self-test follow both rules).
- **Modules.** A module adds state, effects, patterns and illegal encodings, kinds, helpers,
  configuration entries, causes and interrupt hooks; `compose` appends them, so base names are found
  first. A module may write only its own state and the state the base marks `shared` (the toy shares
  its register file, not its flags).

### What is proved, and what is not covered

Every theorem below is kernel-only and has its gate line in `LIFT/Audit.lean`.

| theorem | what it says |
|---|---|
| `embedE_eval`, `embedS_exec`, `embedS_run` | an embedded `ISem` expression has the expression's value; an embedded statement gives the statement's outcome and final state, on every interface |
| `embedE_ty`, `embedS_wt` | an embedded expression has its `ISem` sort; an embedded statement passes ISem+'s type check (when the declarations name its causes) |
| `IsaDesc.engine_sound` | the reference simulator as an engine has the engine contract against the description (`IsaDesc.ref`), from every state |
| `IsaDesc.traceLoop_run`, `IsaDesc.run_eq_runN` | the printed trace's run is `IsaDesc.run`, which is the reference loop `IsaRef.runN` |
| `compose_step` | for a well-formed base and a module with no interrupt hook: the composed step is the base's step on every state whose instruction the module does not claim (none of its patterns or illegal encodings matches the word) |
| `compose_run` | the same for runs, while no state of the base's run holds a word the module claims |
| `IsaDesc.WF.closed`, `PExpr.eval_agree`, `PStmt.exec_agree`, `PStmt.exec_cause` | what `compose_step` rests on: a well-formed description's terms name only what it declares; a term runs the same on interfaces that agree on its names; the causes a body can trap with |
| `toy_wf`, `toyMac_ok`, `toyWithMac_wf`, `toyClash_faults` | the fixtures, decided in the kernel: the toy is well-formed, the extension fits it and composes well-formed, the clashing module has exactly one fault, `clashEncoding` |
| `toy_exits`, `toyWithMac_exits` | the ten programs' exit codes on the toy and on the toy with the extension, decided in the kernel (the same on both, but for the MAC program) |
| `toy_text`, `toyMac_text`, `toyClash_text` | `parse? (render x) = some x` on the three fixtures, decided in the kernel on the text's characters (`IsaDesc.parse?_render`, `Module.parse?_render`: a rendered text reads as its characters) |

Not covered (version 0):
- The text round trip is decided on the fixtures, not proved for every description.
- ISem+ has no type-soundness theorem: that a well-typed term never meets a default value is not stated.
- No ISA but the toy is on the format: RV32 and RV64 keep their own models (`ISem` terms, hand-written
  control layers and engines). The verified compiler does not compile ISem+ yet.
- `compose_step` covers modules without interrupt hooks, on the words they do not claim. The clash check
  (`Module.faults`) is a check only: no theorem uses it.
- Left out of the parts: guards on modes and extensions in the decode part, assembly syntax (a place
  only, `Pattern.asm`), trap syndromes, loops, a choice oracle for unpredictable values, floating
  point, packets, delayed-pc commits, address translation, counters and timers, devices beyond the
  exit device and the counter, loading into a space other than the fetch space, big-endian parcels.
- Hints are declared, rendered, parsed and checked for their names; nothing uses them.
- A trap's value has the register width; an interrupt's value is 0; `wait` retires. Effects are
  atomic updates with a result; a helper may not call a helper.
- The reference simulator keeps its state in functions (each write wraps the old function), so long
  runs are slow. It is a test oracle, not an engine for speed.

**Tests.** `tests/isa_desc_selftest.sh` (quick tier, `isa_desc_selftest`): the three fixtures' text is
their render and reads back; 20 mutants of the toy, 3 of the extension and the clashing module are
each refused by the fault named for it; the ten programs run to their committed traces on the toy,
the toy read from its text and the toy with the extension (so the extension keeps the toy's steps on
them), from their images and from `$readmemh` files; `isa_ref_run` gives the same traces on the text
fixtures; its controls (the clashing module, an undeclared name, a truncated text, a wrong trace).

## Next

| item | for |
|---|---|
| events of a real ISA: a bus request, a commit (an `EventMap` per spec: M3b, M3c) | the traces both routes emit, compared with the RTL's |
| memory as `ByteArray` pages, with a view to `LIFT.Mem` and its lemmas | every `Fast_Engine` simulator |
| program loading on top of `HDLProof.Run.Image` (ELF, `.bin`, `.hex`) | every driver |
| checkpoints (`lift-ckpt v1`, behind the engine's `save?` and `restore?`) | every driver |
| trace and commit-log formats | differential runs against Spike and Sail's C emulator |

Each comes when the first route needs it (milestone M2 or later).
