# LIFT's ISA engines (`IsaEngine`)

An ISA has several simulators in LIFT. RISC-V route 1 has seven today: the profile's `Arch_Model`
(`RV32_Arch_Model`, `RV64_Arch_Model`), the model written for
proofs, and six engines composed of two knobs (G4): an instruction code, `Fast_Engine`'s hand-written arms (`fast`)
or the code generated from the `ISem` terms (`generated`, G3), and a dispatch, fetch and decode every step,
a decode cache (`+cache`, M5b) or basic blocks over the decode cache (`+block`, M5c).
More may come: route 2's generated code. Each one is an **engine**. Drivers, tests and proofs use every engine through one
interface, so each of them is written once.

This document says what an engine is, how to choose one, what is proved about engines, and the
output formats every engine shares. It mirrors the RTL side's
[`pass/lean/tools/formats/engine.md`](../../lean/tools/formats/engine.md) (`Engine`, `Knobs`,
`EngineSelector`).

- Section 1: what an engine is.
- Section 2: how to choose one.
- Section 3: what is proved, and what is not.
- Section 4: the run kit: engines from a step, the commit log, the lockstep harness.
- Section 5: the output formats.
- Section 6: checkpoints.
- Section 7: how to add an engine.

**Why this file is here.** The interface is LIFT's own: its code is in `pass/ISA/Shared` and its
RISC-V instance in the route. All of LIFT's documents live under `pass/ISA`, so a reader or a
downstream port finds them in one tree. `pass/lean/tools/formats` documents the RTL tools
(certificates, checkpoints, RTL engines). A format of one route stays in that route's `formats/`
folder (RISC-V route 1: `commit_log.md`).

The code:

| file | what |
|---|---|
| `pass/ISA/Shared/LIFT/Engine.lean` | the interface, ISA-independent: `Stop`, `IsaRef`, `IsaEngine`, the contract `IsaEngine.SoundWith`, `runByStep`, `IsaEngine.ofStep`, `logRun`, `select` |
| `pass/ISA/Shared/LIFT/Engine_Core_Instance.lean` | an engine as a core engine (`IsaEngine.toEngineCore`), its contract as the core's |
| `pass/ISA/RISCV/Sail_Refined_Simulator/LIFTRV32Sail/Engine.lean` | route 1's reference `archRef`, the engines (`arch` and the six knob engines, `knobEngine`), the selector `selectEngine` |
| `pass/ISA/RISCV/Sail_Refined_Simulator/LIFTRV32Sail/Engine_Knobs.lean` | the knobs: the instruction code and the dispatch, their words and spellings |
| `pass/ISA/RISCV/Sail_Refined_Simulator/LIFTRV32Sail/EngineSound.lean` | each engine's contract, and the selector's |
| `pass/ISA/RISCV/Sail_Refined_Simulator/LIFTRV32Sail/Fast_Engine/Ckpt.lean`, `Fast_Arch_Proof/Ckpt.lean` | the knob engines' checkpoints (`lift-ckpt v1`, section 6) and `restore (save m) = .ok m` |
| `formal/lean/LeanSemanticPrimitives/Sim/Engine_Core.lean` | the core engine structure every Lean engine maps into (`Sim.Engine_Core`), its contract and what follows, stated once |
| `formal/lean/LeanSemanticPrimitives/Sim/Engine_Lockstep.lean` | the one lockstep harness over core engines (`Sim.lockstepLoop`, `Sim.lockstepCompare`) |
| `pass/ISA/RISCV/Sail_Refined_Simulator/LIFTRV32Sail/EngineLockstep.lean` | route 1's instance of the lockstep harness, over any two engines, and the output lines |
| `pass/ISA/RISCV/Sail_Refined_Simulator/LIFTRV32Sail/Sail_Bridge/FastSail.lean` | every engine with the contract equals Sail's model on ClassI (lake) |
| `pass/ISA/RISCV/Sail_Refined_Simulator/LIFTRV64Sail/Engine.lean`, `EngineSound.lean` | RV64's reference `archRef`, the same seven engines (`arch` and the six knob engines), the selector `selectEngine`, their contracts and the selector's |
| `pass/ISA/RISCV/Sail_Refined_Simulator/LIFTRV64Sail/EngineLockstep.lean` | RV64's instance of the lockstep harness, over any two RV64 engines (`rv64_engine_lockstep`) |
| `pass/ISA/RISCV/Sail_Refined_Simulator/LIFTRV64Sail/Profile_Fold.lean` | RV64's `fast`, `generated` and cache dispatch compiled as loops folded to Bare translation and misa's M and C (`run_eq_runFP`, `genRun_eq_runGP`, `run_eq_runCP`, `@[csimp]`; each loop is the engine's own from a state where the four flags hold, `loopFP_eq`, `loopGP_eq`, `loopCP_eq`) |
| `pass/ISA/RISCV/Sail_Refined_Simulator/LIFTRV64Sail/Sail_Bridge/EngineSail.lean` | every RV64 engine with the contract runs as Sail to the program's end (lake) |

Lean names below are written as they read with `open LIFT LIFTRV32Sail`.

## 1. What an engine is

```lean
-- LIFT/Engine.lean
structure IsaEngine (Ref : Type) (σ : Type) where
  name       : String
  load       : HDLProof.Run.Image → Option Nat → σ
  run        : σ → Nat → σ × Stop × Nat
  runStats   : σ → Nat → (σ × Stop × Nat) × Counters
  view       : σ → Ref
  commitLine : σ → σ → Option String
  save?      : Option (σ → ByteArray) := none
  restore?   : Option (ByteArray → Except String σ) := none

inductive Stop where
  | done | unsupported | fuel

abbrev Counters := Array (String × Nat)
```

- `σ` is the engine's own state. An engine keeps whatever makes it fast. `Fast_Engine` keeps machine words,
  a register file of fixed size (`Vector UInt32 33`, read at bounded register numbers with no bound check)
  and memory pages. `RV32_Arch_Model` keeps its own state.
- `Ref` is the ISA's reference state, the one the proofs speak about. For RISC-V route 1 it is
  `RefState := RV32_Arch_Model.Machine × Nat`: `RV32_Arch_Model`'s machine, and the driver's count of steps since the last
  clock tick.

The fields:

- `name` is the word that selects the engine: `fast`, `arch`, `generated`, `fast+cache`, `generated+cache`,
  `fast+block` or `generated+block` (route 1's knob spellings, section 2).
- `load img tohost` is the start state for a program image. `img` comes from `HDLProof.Run.Image`
  (`parseElf`, `imageOfBin`, `imageOfHex`). `tohost` is the address of the program's exit device:
  for RISC-V, HTIF's `tohost` symbol (`HDLProof.Run.elfSymbol? b "tohost"`).
- `run s n` runs at most `n` steps. It returns the state, why it stopped, and the steps left of
  the budget:
  - `done`: the program reported its end (RISC-V: HTIF);
  - `unsupported`: a step the engine does not model (route 1: a compressed instruction before M4's C
    slice; no step since, `selectEngine_ne_unsupported`);
    the state is the one before that step;
  - `fuel`: the budget ran out; 0 steps are left.
  One step is `run s 1`.
- `runStats s n` is the same run, with the engine's counters. A counter names a path and counts the
  steps on it, so the counters add up to the steps run. `fast` has two, `fast` and `slow`: its fast
  path and `RV32_Arch_Model`'s own step. `arch` has one, `arch`.
- `view s` is the reference state that `s` stands for. Use it to report, to compare two engines, or
  to state a theorem. It may cost something: call it where you need it, not every step of a fast
  loop.
- `commitLine s s'` is the commit-log line of the step from `s` to `s'`, if that step retired an
  instruction. For RISC-V it is Spike's `--log-commits` syntax
  ([`commit_log.md`](../RISCV/Sail_Refined_Simulator/formats/commit_log.md)), the same text on every
  engine.
- `save?` and `restore?` are checkpoints, when the engine has them (section 6).

### How to hold the state

1. Hand the state from one call to the next as an argument. `run` and `runStats` are pure functions.
2. Do not keep a second reference to a state while an engine runs from it. `Fast_Engine` updates its pages
   in place only when nothing else holds them. A view of a `Fast_Engine` state holds its pages.
3. A driver loads each engine's state separately. Two engines never share a state.
   `EngineLockstep.loadIO` and `lift_run`'s `loadIO` are not inlined for this reason.
4. The fast path of a driver is one call: `run s n` with the whole budget. The engine's own loop
   runs inside it. `lift_run` does this.

### The core engine

`IsaEngine` does not change. The RTL routes have their own interface (`Compiler.Engine σ`,
[`pass/lean/tools/formats/engine.md`](../../lean/tools/formats/engine.md)). Both map into one core
structure, `Sim.Engine_Core` (`formal/lean/LeanSemanticPrimitives/Sim/Engine_Core.lean`), which a
lockstep harness or a theorem uses to see any engine one step at a time:

- `IsaEngine.toEngineCore E` (`LIFT/Engine_Core_Instance.lean`, apart from `Engine.lean` so that
  `lift_run` does not import the core) is `E` as a core engine. Its start is `(img, tohost)`. Its step takes
  no input and gives no output: it is `run s 1`, which either took the step (`fuel`: the budget of
  one is spent) or stopped (`done`, `unsupported`). Its counting step is `runStats s 1`, its log
  line `commitLine`, its checkpoints `save?` and `restore?`.
- `IsaRef.toEngineReference R` is the reference as a core reference: one step of `R.runN`.
- `run s n`, the whole budget in one call, stays `IsaEngine`'s: the core has no run with a budget.

[`sim/formats/engine-interfaces.md`](../../../sim/formats/engine-interfaces.md) compares the core,
both Lean structures and the native simulator's `Native_state_image` and `Rt`, field by field.

## 2. How to choose an engine

```lean
-- LIFT/Engine.lean
structure AnyEngine (Ref : Type) where
  σ      : Type
  engine : IsaEngine Ref σ

def select (engines : List (AnyEngine Ref)) (name : String) : Except String (AnyEngine Ref)

-- LIFTRV32Sail/Engine_Knobs.lean
inductive DispatchKnob where | step | cache | block
structure Knobs where
  code     : Instruction_Code.CodeKnob := .hand        -- words: fast (.hand), generated
  dispatch : DispatchKnob := .step                     -- words: step, cache, block
def Knobs.apply? (kn : Knobs) (word : String) : Option Knobs
def Knobs.parse (spelling : String) : Option Knobs      -- '+'-separated words over the defaults
def Knobs.name (kn : Knobs) : String                    -- the canonical spelling

-- LIFTRV32Sail/Engine.lean
def knobEngine : Knobs → Engine Fast_Engine.M
def engines : List (AnyEngine RefState) :=              -- fast, arch, generated, fast+cache, generated+cache,
  ...                                                   -- fast+block, generated+block
def defaultEngine : String := "fast"
def canonicalEngineName (name : String) : String
def selectEngine (name : String) : Except String (AnyEngine RefState) :=
  select engines (canonicalEngineName name)
```

- **The knobs (G4)**, as the RTL engines' `Knobs` (`pass/lean/tools/formats/engine.md` §2): an engine of
  route 1 is an **instruction code**, which runs one decoded instruction, and a **dispatch**, which finds
  it and runs the steps.

  | knob | default | words | what it selects |
  |---|---|---|---|
  | `code` | `.hand` | `fast` (`.hand`), `generated` | `Fast_Engine`'s hand-written arms, or G3's functions generated from the `ISem` terms (`Instruction_Code/`) |
  | `dispatch` | `.step` | `step`, `cache`, `block` | fetch and decode every step (`Step_Dispatch/`), a decode cache (`Cache_Dispatch/`, M5b), basic blocks over the decode cache (`Block_Dispatch/`, M5c) |

  `Knobs.parse` applies the words of a spelling, joined by `+`, in order to the defaults; a later word
  overrides an earlier one of the same knob (`fast+cache`, `cache` and `fast+step+cache` are the same
  knobs). `Knobs.name` is the canonical spelling, the engine's `name`. `knobEngine` maps the knobs to
  the six engines; `arch` is the reference and takes no knobs.
- **Each dispatch is proved once, for every instruction code with the contract**
  (`Instruction_Code/Contract.lean`: the code's arms in continuation style are their direct form's
  `elim`, `miss` only at the unknown instruction, a store changes only its own word, the code's step is
  `RV32_Arch_Model`'s driver step on the view). Each code proves the contract once (`handContract`,
  `generatedContract`), and every combination has the engine contract by instantiation
  (`knobEngine_sound`, section 3).
- `selectEngine name` returns the engine whose name is `name`'s canonical name: a knob spelling
  stands for its canonical spelling.
- **Old words.** `cache` and `block`, the words of M5b's and M5c's engines, are knob spellings: they
  select `fast+cache` and `fast+block`. An engine selected by them is called by its canonical name (in
  the lockstep lines and the `stats` counters). The deprecated aliases `gen` (`generated`'s name before
  the explicit names) and `cached` (M5b's engine) were removed once the census used the canonical
  names: they are unknown engines.
- An unknown name gives the message `unknown engine <name> (engines: fast, arch, generated, fast+cache,
  generated+cache, fast+block, generated+block)`.
- `AnyEngine` holds a type, so it lives in `Type 1`, and an `IO` action cannot return it. Match on
  `selectEngine`'s result, and hand the engine to a function that is generic in `σ`:

```lean
match selectEngine name with
| .error e => IO.eprintln e
| .ok sel => runWith sel.engine ...      -- runWith {σ : Type} (E : Engine σ) ... : IO UInt32
```

### The engines of RISC-V route 1

| name | engine | `σ` | its run | speed |
|---|---|---|---|---|
| `fast` (the default) | `fastEngine` | `Fast_Engine.M` | `Fast_Engine.run`, the tail-recursive loop, unchanged (compiled as `Profile_Fold.runFP`, the loop folded to the profile's `misa`, by a `@[csimp]` theorem) | 88 to 109 MIPS on M0's workloads (the server's census, `census/LIFT_speed.tsv`, 2026-12-14, with the speed passes of G4, of 2026-12-12 and of 2026-12-14) |
| `arch` | `archEngine` | `ArchState` (the page table of the bytes written, the machine, the tick count) | `runByStep` on `archStep`: `RV32_Arch_Model.driverStep` on the view (`Arch_Engine.driverStepFP`, which also gives the bytes of the step's store), then those bytes into the page table (`Arch_Engine.fold`) and the registers into an array (`compactX`) | 0.13 to 0.18 MIPS on M0's workloads at `max:1000000`, 1.30 to 1.43 times its speed before the step gave the bytes of its store (census, 2026-12-25); whole runs 0.11 to 0.15 MIPS before that (7 rounds, census, 2026-12-24); linear in the run's length (before the page-table fold of 2026-12-22, memcpy's first 20,000 steps took 152 s, quadratic) |
| `generated` (G3) | `generatedEngine` | `Fast_Engine.M` | `Generated_Engine.genRun`: `Fast_Engine.loop` with `Generated_Engine.genStepF` (`Fast_Engine`'s guards and decoder, then the functions generated from the `ISem` terms, else `Fast_Engine`'s slow path) | 92 to 118 MIPS, 1.03 to 1.08 times `fast` (census, 2026-12-14; runs re-kept under the timing tool's drop rule on 2026-12-25) |
| `fast+cache` (M5b's `cached`) | `cachedEngine` = `knobEngine ⟨.hand, .cache⟩` | `Fast_Engine.M` | `Cache_Dispatch.run .hand` (`Cached_Engine.run`): `Fast_Engine`'s guards, arms and slow path with a decode cache; HTIF's `done` tested only after a slow step | 107 to 155 MIPS, 1.22 to 1.43 times `fast` (census, 2026-12-14) |
| `fast+block` (M5c's `block`) | `blockEngine` = `knobEngine ⟨.hand, .block⟩` | `Fast_Engine.M` | `Block_Dispatch.run .hand` (`Block_Engine.run`): runs of basic blocks over the decode cache (the guards, the interrupt test, the fuel test and the counters once per run of blocks), then the cache's step | 198 to 353 MIPS, 2.26 to 3.27 times `fast` (census, 2026-12-14) |
| `generated+cache` (G4) | `generatedCacheEngine` = `knobEngine ⟨.generated, .cache⟩` | `Fast_Engine.M` | `Cache_Dispatch.run .generated`: the decode cache over the generated arms | 88 to 116 MIPS, 0.93 to 0.99 times `generated` (census, 2026-12-14) |
| `generated+block` (G4) | `generatedBlockEngine` = `knobEngine ⟨.generated, .block⟩` | `Fast_Engine.M` | `Block_Dispatch.run .generated`: basic blocks over the generated arms | 203 to 371 MIPS, 1.02 to 1.07 times `fast+block` (census, 2026-12-14) |

- The compiled runs of the three engines over the hand-written arms (`fast`, `fast+cache`, `fast+block`) are
  folded to the profile's `misa` (`Profile_Fold.lean`): while the state's `misa` is RV32IMC's reset
  value, the decoder and the jump check read it as a constant; after a slow step that changes `misa` the run
  goes on in the engine's own loop. Each is a `@[csimp]` theorem (the table of theorems below), so the runs
  above are what the theorems speak of. The three engines over the generated arms run their own loops (folded,
  they were 2% to 6% slower).
- `fast` is the simulator. Its counters are `fast` and `slow`. Its commit line is
  `Fast_Engine.commitLine`.
- `arch` is the reference, `RV32_Arch_Model` itself, kept compact so that a step takes the same time however long
  the run (`RV32_Arch_Model`'s registers and memory are functions, and each write wraps the old function in one
  more layer). After each step it reads the 32 registers into an array (`compactX`); `compactX_eq` proves this
  changes nothing. Its state (`ArchState`) holds the bytes written so far in a page table (4 KiB pages in a
  hash map, `Arch_Engine/Pages.lean`) and a machine whose memory is the program image; its view is that
  machine reading the table first and the image below it (`Arch_Engine.overlay`). Its step is
  `Arch_Engine.driverStepFP`: `RV32_Arch_Model.driverStep` written in three parts, the first of which also gives
  the bytes of the store of the instruction it decoded (since 2026-12-24; before, the fold fetched and decoded
  the instruction a second time, `Fast_Engine.footprint`). After each step those bytes go into the table
  (`Arch_Engine.fold`). The view needs no invariant: `driverStepFP`'s step is the driver step
  (`Arch_Engine.driverStepFP_fst`), and the fold keeps the memory for every table and every step
  (`Arch_Engine.fold_mem`, from the frame of the step, `Arch_Engine.driverStepFP_frame`). Its one counter is
  `arch`.
- `generated` (milestone G3) runs `Fast_Engine`'s state; its step's instruction semantics are the code of the
  `ISem` terms, compiled and specialized (`Generated_Engine/Funs.lean`), proved through the compiler's theorem. Its
  counters are `generated` (steps on the generated functions) and `slow`. Its commit line is
  `Fast_Engine.commitLine`.
- `fast+cache` (milestone M5b's `cached`; since G4 the cache dispatch `Cache_Dispatch` over the hand-written arms,
  and `generated+cache` the same dispatch over the generated arms) runs `Fast_Engine`'s state with a decode cache
  (`Cache_Dispatch/Step.lean`): for each RAM
  word a fast step has run, `fastDecode`'s result, in a table of RAM pages (an array of 1024 entries
  per page that has any); a step runs the recorded instruction, or on a miss fetches and decodes as
  `Fast_Engine` does and records it. A store on the fast path drops the entry of the word it writes; every
  slow step drops the whole cache. HTIF's `done` is tested once at the start and then only after a
  slow step (a fast step never changes `k`: `Step_Dispatch.stepOf_next_k`, for every code). The cache lives inside one `run`
  (it starts empty), so the state, `load`, `view` and commit line are `fast`'s. Its counters are
  `fast+cache` (steps on the fast path) and `slow`.
- `fast+block` (milestone M5c's `block`; since G4 the block dispatch `Block_Dispatch` over the hand-written arms,
  and `generated+block` the same dispatch over the generated arms) runs `Fast_Engine`'s state with the decode
  cache and the cache's step, and basic blocks over the cache (`Block_Dispatch/Step.lean`). A block is the run of cache entries from a pc to the first taken
  branch or jump, word with no entry, instruction whose own guard fails, store to a word with an entry,
  or page end; a taken branch or jump to a 4-aligned target goes straight into the target's block. A
  run of blocks tests no guard per instruction: the fetch guard is the cache's (an entry exists only
  where `ramOK k pc 3` held, and a slow step, the only one that changes `k`, drops the cache); one
  budget of steps covers interrupts (`irqBudget`: unlimited when interrupts are off in Machine mode or
  the timer's is masked and none is pending, else up to `mtime` reaching `mtimecmp`) and fuel; the
  counters (`minstret`, `mcycle`, `mtime`, `mip.MTI`, the clock's parity) are updated once at its end
  (`adv`). Then one step of the cache, as the cache's loop takes it. Invalidation is the cache's: a store
  drops its word's entry (and ends the run of blocks when there was one), a slow step drops the cache.
  Its state, `load`, `view` and commit line are `fast`'s. Its counters are `fast+block` (steps on the
  fast path, in blocks or by the cache's step) and `slow`; they do not split the two kinds of fast step,
  because `logRun` runs one step at a time and its counters must equal `runStats`'.

### `lift_run`

```
lift_run <elf> [engine:<spelling>] [max:N] [stats] [log:commits:<file>]
```

- `engine:<spelling>` selects the engine by its knobs (`engine:generated+block`) or `engine:arch`; the
  default is `fast`.
- `engine:cache` and `engine:block` are knob spellings of `fast+cache` and `fast+block`.
- An unknown engine exits 2, before the file is read, with the message above and the usage message
  (its third line names the knob words). `engine:gen` and `engine:cached`, the removed aliases, are
  unknown engines.
- Every engine prints the same line (section 5).

A core's own profile (a `Profile` value with its own reference and an engine built by
`IsaEngine.ofStep`, with its contract) is run by its repository's driver through this interface
(`load`, `run`, `logRun`); `lift_run` runs route 1's engines only.

## 3. What is proved

### The contract

```lean
-- LIFT/Engine.lean
structure IsaRef (Ref : Type) where
  start : HDLProof.Run.Image → Option Nat → Ref
  step  : Ref → Option Ref
  done  : Ref → Bool

def IsaRef.runN (R : IsaRef Ref) (n : Nat) (r : Ref) : Ref × Stop × Nat := runByStep R.step R.done n r

structure IsaEngine.SoundWith (E : IsaEngine Ref σ) (R : IsaRef Ref) (Inv : σ → Prop) : Prop where
  load  : ∀ img tohost, E.view (E.load img tohost) = R.start img tohost
  run   : ∀ s, Inv s → ∀ n, Inv (E.run s n).1 ∧ (E.view (E.run s n).1, (E.run s n).2) = R.runN n (E.view s)
  stats : ∀ s n, (E.runStats s n).1 = E.run s n
  ckpt  : ∀ sv rs, E.save? = some sv → E.restore? = some rs → ∀ s, Inv s →
    ∃ s', rs (sv s) = .ok s' ∧ Inv s' ∧ E.view s' = E.view s
```

In words:
- `R` is the reference: its start state, its step, and when the program has ended. `R.runN` is its
  loop: at most `n` steps, stopping when the program ends or at a step it does not model.
- A loaded state stands for the reference's start state.
- From a state with the invariant `Inv`, a run of `n` steps keeps `Inv`. Seen through `view`, it is
  `n` steps of the reference's loop, with the same stop reason and the same steps left.
- The counting run is the run.
- A restored checkpoint has `Inv` and stands for the state that was saved.

For RISC-V route 1 the reference is `archRef`, `RV32_Arch_Model`'s driver loop:
- `start` is `archStart`: `RV32_Arch_Model.init` at the image's entry, HTIF at `tohost`, memory the image's
  bytes below 2^32 (0 elsewhere), and a tick count of 0;
- `step` is `RV32_Arch_Model.driverStep`: Sail's `try_step`, then `tick_clock` every second step;
- `done` is HTIF's end.
`archRef_runN` says that `archRef.runN` is M2.3's `Fast_Engine.archRunN`. So the contract's run part has
M2.3's form, `(view (run s n).1, (run s n).2) = Fast_Engine.archRunN n (view s)`.

### The theorems

All are kernel-only. Each has an `#audit_axioms` line, which fails the build on any axiom other than
`propext`, `Classical.choice` and `Quot.sound`.

ISA-independent (`LIFT/Engine.lean`, gate in `LIFT/Audit.lean`):

| theorem | says | assumes |
|---|---|---|
| `runByStep_view` | `runByStep` on a step keeps `Inv`, and is the reference's loop on the view | the step keeps `Inv` and is the reference's step on the view; `done` is the reference's on the view |
| `IsaEngine.ofStep_sound` | the engine of a step (`IsaEngine.ofStep`) has the contract | as above, and its load is the reference's start |
| `IsaEngine.SoundWith.run_load` | from a loaded state with `Inv`, a run is the reference's loop from its start | the contract |
| `IsaEngine.SoundWith.agree` | two engines with the contract, loaded from the same image, end `n` steps in the same reference state, stop reason and steps left | the contracts; each loaded state has its `Inv` |
| `select_mem` | `select` returns an engine of the list, with the name asked for | nothing |
| `IsaEngine.SoundWith.toEngineCore` | the engine as a core engine has the core's contract (`Sim.Engine_Core.SoundWith`) against `R.toEngineReference` | the contract |
| `IsaEngine.SoundWith.halts_as` | the engine as a core engine stops exactly where and why the reference does (`Sim.Engine_Core.Halts_As`) | the contract |

What follows from the core's contract is stated once for every Lean engine, RTL or ISA
(`Sim/Engine_Core.lean`, gate in `Sim/Audit.lean`): a run is the reference's run (`trace_inv`,
`SoundWith.trace_load`, `trace_halts`, `trace_exact`), and two engines with the contract and exact
stops take the same step from states that view the same (`step_agree`: what the lockstep harness
checks) and run alike from one start (`SoundWith.agree`, `trace_agree_exact`).

RISC-V route 1 (`LIFTRV32Sail/EngineSound.lean`, gate in `LIFTRV32Sail/Audit.lean`):

| theorem | says | assumes |
|---|---|---|
| `archRef_runN` | `archRef.runN n s = Fast_Engine.archRunN n s` | nothing |
| `fastEngine_sound` | `fastEngine.SoundWith archRef Fast_Arch_Proof.Inv` (the contract, with `Fast_Engine`'s invariant) | nothing |
| `fastEngine_run_view` | `(view (run m n).1, (run m n).2) = Fast_Engine.archRunN n (view m)` for `fast` (M2.3's `runN_view` restated) | `Fast_Arch_Proof.Inv m` |
| `fastEngine_load_inv` | `fast`'s loaded state has `Fast_Arch_Proof.Inv` | the loaded pages are well formed, `PagesOK (Fast_Engine.pagesOf img)` |
| `archEngine_sound` | `archEngine.SoundWith archRef (fun _ => True)` | nothing |
| `archEngine_run_view` | the same form for `arch` | nothing |
| `compactX_eq`, `archView_load`, `archStep_view` | compacting `RV32_Arch_Model`'s registers changes nothing; `arch`'s loaded state stands for `archStart`; `arch`'s step, seen through `archView`, is `RV32_Arch_Model.driverStep` on the view, from every state | nothing |
| `Arch_Engine.fold_mem` | from a machine whose memory is the page table's over a base, the table after the fold of a driver step holds the step's memory at every address (`Arch_Engine/Fold.lean`, with `overlay_setByte`, `overlay_setBytes_map`, `overlay_empty`, and the frame of each instruction table, `ISem.semOf_frame`, `ISem.semOfC_frame`) | nothing |
| `generatedEngine_sound` | `generatedEngine.SoundWith archRef Fast_Arch_Proof.Inv` (the contract, with `Fast_Engine`'s invariant; from `Generated_Engine.genStep_view`, the compiler's theorem and `semOf.sound`) | nothing |
| `generatedEngine_run_view` | the same form as `fastEngine_run_view` for `generated` | `Fast_Arch_Proof.Inv m` |
| `generatedEngine_load_inv` | `generated`'s loaded state has `Fast_Arch_Proof.Inv` | `PagesOK (Fast_Engine.pagesOf img)` |
| `Instruction_Code.handContract`, `Instruction_Code.generatedContract` (G4) | the hand-written arms and the generated arms meet the instruction-code contract (`Instruction_Code/Contract.lean`); `stepOf_hand`: the hand code's step is `Fast_Engine.stepF`; `stepOf_generated`: the generated code's is `Generated_Engine.genStepF` | nothing |
| `Step_Dispatch.loop_eq`, `Step_Dispatch.step_view`, `Step_Dispatch.loop_hand`, `Step_Dispatch.loop_generated` (G4) | for any code with the contract, the step dispatch's loop is `runByStep` on the code's step, `RV32_Arch_Model`'s driver step on the view; it is `Fast_Engine.loop` for the hand code and `genLoop` for the generated code | the contract |
| `Cache_Dispatch.run_eq` (G4; M5b) | `Cache_Dispatch.run code m n = Step_Dispatch.run code m n`, for any code with the contract (a simulation under `CacheOK`: `Cache_Dispatch.stepC_sim`, `stepC_ok`, `loopC_eq`) | the contract; `Fast_Arch_Proof.Inv m` |
| `Block_Dispatch.run_eq_cache` (G4; M5c) | `Block_Dispatch.run code m n = Cache_Dispatch.run code m n`, for any code with the contract (`loopB_eq`: a run of blocks is that many fast steps of the cache's loop, `execBlock_sim`; the mtime bound `irq_adv`; `FetchOK`, `stepC_fok`) | the contract |
| `Fast_Engine.rd16_eq_rd16F`, `rd32_eq_rd32F`, `wr16_eq_wr16F`, `wr32_eq_wr32F`, `Cache_Dispatch.stepC_eq_stepCF`, `Block_Dispatch.enterBlock_eq_enterBlockF` (G4's speed passes) | the compiled code's forms equal the forms the proofs use: reads with one bound check and the page borrowed, writes with one bound check, the cache's entry read in place, the budget of a run of blocks kept as a target slot, each straight-line part's end computed at its entry (`execBlockF_eq`); `@[csimp]`, so every theorem above holds of the compiled code with its statement unchanged | nothing |
| `Profile_Fold.run_eq_runFP`, `run_eq_runCP`, `run_eq_runBP` | the run of each engine over the hand-written arms is its run with the test of `misa` at the start: the loop folded to the profile's `misa` (RV32IMC, `profileMisa`) while the state's `misa` is it, the engine's own loop after a slow step that changes it (`loopFP_eq`, `loopCP_eq`, `loopBP_eq`); the cache and block dispatches' runs over the generated arms are their own loops; `@[csimp]`, so the compiled engines run these loops and every theorem above holds of them with its statement unchanged | nothing (a fast step keeps `K`, read off the steps' code) |
| `cacheDispatchEngine_sound`, `blockDispatchEngine_sound` (G4) | the cache and the block dispatch over any code with the contract have the contract, with `Fast_Engine`'s invariant | the code's contract |
| `knobEngine_sound` (G4) | every engine the knobs compose (`knobEngine kn`) has the contract, with `Fast_Engine`'s invariant | nothing |
| `Cached_Engine.run_eq` | `Cached_Engine.run m n = Fast_Engine.run m n`: `fast+cache`'s run is `fast`'s (`Cache_Dispatch.run_eq` at `handContract`, then `Step_Dispatch.run_hand`) | `Fast_Arch_Proof.Inv m` |
| `Cached_Engine.stepF_next_k` | a step of `Fast_Engine.stepF` that ends on the fast path (`.next`) leaves `k`, so HTIF's `done`, unchanged (`Step_Dispatch.stepOf_next_k` at the hand code) | nothing |
| `cachedEngine_sound`, `generatedCacheEngine_sound` | `cachedEngine` (`fast+cache`) and `generatedCacheEngine` have the contract (`cacheDispatchEngine_sound` at `handContract` and `generatedContract`; `cachedEngine_run`: its run is `fast`'s; `generatedCacheEngine_run`: `generated`'s) | nothing |
| `cachedEngine_run_view` | the same form as `fastEngine_run_view` for `fast+cache` | `Fast_Arch_Proof.Inv m` |
| `cachedEngine_load_inv` | `fast+cache`'s loaded state has `Fast_Arch_Proof.Inv` | `PagesOK (Fast_Engine.pagesOf img)` |
| `Block_Engine.run_eq_cache` | `Block_Engine.run m n = Cached_Engine.run m n`: `fast+block`'s run is `fast+cache`'s (`Block_Dispatch.run_eq_cache` at `handContract`) | nothing |
| `Block_Engine.run_eq` | `Block_Engine.run m n = Fast_Engine.run m n` (with `Cached_Engine.run_eq`) | `Fast_Arch_Proof.Inv m` |
| `blockEngine_sound`, `generatedBlockEngine_sound` | `blockEngine` (`fast+block`) and `generatedBlockEngine` have the contract (`blockDispatchEngine_sound` at `handContract` and `generatedContract`; `blockEngine_run`: its run is `fast`'s; `generatedBlockEngine_run`: `generated`'s) | nothing |
| `blockEngine_run_view` | the same form as `fastEngine_run_view` for `fast+block` | `Fast_Arch_Proof.Inv m` |
| `blockEngine_load_inv` | `fast+block`'s loaded state has `Fast_Arch_Proof.Inv` | `PagesOK (Fast_Engine.pagesOf img)` |
| `Fast_Engine.runStats_run`, `Fast_Engine.loopStats_loop`, `Fast_Engine.runN_eq_runByStep` | `Fast_Engine`'s counting loop runs as its loop; `Fast_Engine.runN` is `runByStep` on `Fast_Engine.step` | nothing |
| `selectEngine_sound` | every engine `selectEngine` returns has the contract, and its loaded state has its invariant | `PagesOK (Fast_Engine.pagesOf img)` |
| `selectEngine_run` | `lift_run engine:<name>`: the selected engine's run (plain and counting) from the loaded image is `Fast_Engine.archRunN n (archStart img tohost)` | `PagesOK (Fast_Engine.pagesOf img)` |
| `archStart_image` | `archStart img tohost` is `RV32_Arch_Model.init` on the image's memory, `Fast_Arch_Proof.imageMem img` (the loader proved, `Fast_Arch_Proof/Loader.lean`: `pagesOf_ok`, `viewMem_pagesOf`) | nothing |
| `fastEngine_load_inv_image` | `fast`'s loaded state has `Fast_Arch_Proof.Inv`, for every image | nothing |
| `selectEngine_loaded` | every engine `selectEngine` returns has the contract, and its loaded state has its invariant, for every image | nothing |
| `selectEngine_run_image` | `lift_run engine:<name>`: the selected engine's run (plain and counting) from the loaded image is `RV32_Arch_Model`'s driver loop from `RV32_Arch_Model.init` on the image's memory | nothing |

What the contract gives on Sail's model (`LIFTRV32Sail/Sail_Bridge/FastSail.lean`, lake, gate in
`LIFTRV32Sail/Sail_Bridge/Audit.lean`):

| theorem | says | assumes |
|---|---|---|
| `engine_eq_sail_on_classI` | for any engine `E` with the contract: `n` steps of `E` and `n` iterations of Sail's loop (`loop.while_0 n`, Sail's own generated fuel loop) end in states related by `Rel`, with the same tick count and the frame kept, and `E` ran all `n` steps | `E.SoundWith archRef Inv`, `Inv m`, `Rel (E.view m).1 s`, HTIF running, `ClassIRun n (E.view m)` |
| `fastEngine_eq_sail_on_classI`, `archEngine_eq_sail_on_classI` | its two instances | as above, for each engine |
| `fast_eq_sail_on_classI` | M2's statement, on `Fast_Engine.runN` | as above, for `Fast_Engine` |
| `engine_eq_sail_from_image` (`Sail_Bridge/EndToEnd.lean`) | from a program image: `n` steps of `E` from its loaded state, and Sail's start sequence followed by `n` iterations of its loop from the oracle's start state, end in states related by `Rel`; `E` ran all `n` steps; Sail's `loop` passes through that state | `E.SoundWith archRef Inv`, every loaded state has `Inv`, the entry even, `ClassIRun n (archStart img tohost)`, Sail's RAM fully filled at the start (`ramKiB`); for `loop`, `n ≤ 2 ^ 62` |
| `lift_eq_sail_from_image` | the same for the engine `selectEngine name` returns | as above, without the engine's two |

**How a new engine gets the Sail result.** It proves its contract, `E.SoundWith archRef Inv`, and
nothing about Sail. `engine_eq_sail_on_classI E h` is then its theorem. The proof goes through
`RV32_Arch_Model`: the contract says the engine runs `RV32_Arch_Model`'s driver loop (`Fast_Engine.archRunN`); M2.4's
`arch_eq_sail_on_classI` takes that loop to Sail's; `archRunN_agree` joins the two forms of the
loop. The engine's proof of its contract is what costs: a step lemma against `RV32_Arch_Model` (as M2.3's
`step_view`). `IsaEngine.ofStep_sound` turns a step lemma into the contract.

### What the theorems assume

- `Inv` at the start. `fast` needs well-formed pages, `PagesOK (Fast_Engine.pagesOf img)`: every page empty
  or 4,096 bytes long. The loader `pagesOf` is proved to give that for every image
  (`Fast_Arch_Proof/Loader.lean`, `pagesOf_ok`), so `selectEngine_loaded` and `selectEngine_run_image` assume
  nothing. `arch` needs nothing.
- For the Sail result: `Rel` between the start and Sail's state, and a ClassI run. The start is
  proved related to Sail's start sequence (`Sail_Bridge/OracleStart.lean`, `oracle_start_rel`) when Sail's
  start state is the oracle's with the whole RAM filled and the entry is even. The oracle fills 64
  KiB by default; that its runs equal those from the filled state is tested, not proved.

### What is not proved

- The loops that print. `IsaEngine.logRun` (the commit log), the lockstep harness, and `lift_run`'s
  `main` are programs that call `run`, `runStats` and `commitLine`; the program itself has no proof.
  `commitLine` has none either: it is a report, compared with Spike's and Sail's in the tests.
- That `logRun` stops where `run` stops. It calls `runStats s 1` step by step; the tests compare
  them (`engine_lockstep runs`).
- The ELF reader, and finding `tohost` (the loader `pagesOf` is proved).
- The native code: the Lean compiler, the C compiler and Lean's runtime.
- Speed.

## 4. The run kit

### Engines from a step

```lean
def runByStep (step : α → Option α) (done : α → Bool) : Nat → α → α × Stop × Nat
def IsaEngine.ofStep (name load step done view commitLine) : IsaEngine Ref σ
```

`runByStep` is the loop every engine is compared with. `IsaEngine.ofStep` makes an engine of a
step: its run is `runByStep`, and its one counter, named after the engine, counts the steps. `arch`
is made this way. An engine with a loop of its own (`fast`) defines `run` itself and proves it equal
to `runByStep` on its step.

### The commit log

```lean
def IsaEngine.logRun (E : IsaEngine Ref σ) (emit : String → IO Unit) (s : σ) (n : Nat) :
    IO ((σ × Stop × Nat) × Counters)
```

It runs at most `n` steps, one at a time (`runStats s 1`), and hands each step's commit line to
`emit`. It ends as `run s n` ends, with the engine's counters. `lift_run log:commits:<file>` passes
the file's `putStrLn`; a test passes a buffer.

### The lockstep harness (RISC-V route 1)

`EngineLockstep.runImage E₁ E₂ name img tohost max` runs two engines side by side, one step each at
a time, and compares their views after every step. It is route 1's instance of LiveHD's one lockstep
harness (`Sim.lockstepLoop`, `formal/lean/LeanSemanticPrimitives/Sim/Engine_Lockstep.lean`) on the
two engines as core engines (`IsaEngine.toEngineCore`): the harness steps both and hands the results
to route 1's checker (`EngineLockstep.lockstepChecker`), which compares them and reports.

- `E₁` is the engine under test. At the end its memory is read at the image's bytes and the first
  64 KiB of RAM: cheap for `fast`, slower for `arch`.
- `E₂` gives each step's pc, instruction and store bytes (`Fast_Engine.footprint` on its view before the
  step).
- Compared after every step: pc, nextPC, the 32 stored registers, the privilege, every CSR,
  `minstret_increment`, the HTIF state, the tick count, and the bytes of the step's store. At the
  end: every store's bytes, and the bytes `E₁` changed.
- No view is held across a step: the step's pc, fetch and store addresses are kept as plain values.

Drivers:
- `fast_lockstep` (`tests/fast_lockstep.lean`) is the harness on (`fast`, `arch`), with its own
  control, which perturbs `Fast_Engine`'s state.
- `engine_lockstep <A> <B> selftest | control | random | runs | smc | <elf>`
  (`tests/engine_lockstep.lean`) runs it on any pair.
  - `control` perturbs `A`'s view in nine fields, from step 40 of the `traps` self-test on; each must
    be reported in its field. Three broken copies of `A` (its counters one too many, its commit
    lines changed, its run one step short) must each be reported by `runs`' comparison.
  - `runs` runs each program by each path `lift_run` takes (`run`, `runStats`, `logRun`) on both
    engines: the same end, the same steps left, counters that add up to the steps, the same commit
    log.
  - `smc` (milestone M5b) runs six self-modifying programs the same way (an instruction rewritten by
    SW, SH, SB, by a SW from another page, and, since M5c, by a SW that itself runs inside a block,
    rewriting the loop's first instruction or the instruction right after it, after it ran), and each
    program's own check must pass: an engine with a decode cache must drop what a store overwrites.
    Step by step, each step is a run of one step, so a cache inside `run` starts empty at every step;
    only whole runs reach its hits. For `fast+block`, a run of one step has a budget of 0, so step by step
    it is `fast+cache`'s step; only whole runs reach its blocks.
- The Sail oracle's lockstep, `lift_lockstep` (`Sail_Oracle/Lockstep.lean`, lake only), compares `RV32_Arch_Model`
  with Sail's model. It is another instance of the same harness (`Sim.lockstepLoop`), on Sail's model
  and `RV32_Arch_Model` as core engines of its own (`sailLockstepEngine`, `archLockstepEngine`: one
  `try_step` each, as the oracle's loop runs them; the Sail model is built by lake only, so it is not
  an `IsaEngine` of `.build-proj.sh`'s build), with its own checker (the waiting flags, the oracle's
  clock, the Sail registers). It prints its lines with the harness's line functions, so its output
  has the same format.
- `cert_run lockstep:<route>`, on the RTL side, is a third instance: its run steps the design itself
  (a closed loop with a host), and `Sim.lockstepCompare` compares that step with the second route's.

## 5. The output formats

### The run line

Every engine, through `lift_run`, prints one line:

```
<name> <verdict> steps=<n> minstret=<n> time_s=<s> mips=<x>[ <counter>=<n>... <first counter>_pct=<p>]
```

- `<verdict>`: `PASS` (HTIF exit code 0), `FAIL(<code>)`, `UNSUPPORTED(pc=0x<8 digits>)` or `TIMEOUT`.
- `steps`: the steps run; `minstret`: from the view at the end.
- `time_s`: the run alone, not the loading; `mips`: `minstret` per microsecond.
- With `stats`: each counter as `<name>=<n>`, then the first counter's share of the steps, in percent.
  `fast`: ` fast=<n> slow=<n> fast_pct=<p>`. `arch`: ` arch=<n> arch_pct=<p>`. `generated`:
  ` generated=<n> slow=<n> generated_pct=<p>`. The cache and block engines name their first counter as
  themselves: `fast+cache`: ` fast+cache=<n> slow=<n> fast+cache_pct=<p>`; `fast+block`:
  ` fast+block=<n> slow=<n> fast+block_pct=<p>`; the same for `generated+cache` and `generated+block`. (Before G4,
  M5b's and M5c's engines printed ` cached=…` and ` block=…`.)

`lift_oracle`, the Sail model run as a test oracle (lake only), prints the same fields, with
`ERROR(<msg>)` as a further verdict and no counters.

### The lockstep lines

One line per program, then detail lines:

```
<name> SAME steps=<n> verdict=<v> minstret=<n>[ <counter>=<n>]
<name> UNSUPPORTED step=<n> pc=0x<8> half=0x<4> (compressed; Arch models C at M4)[ <counter>=<n>]
<name> DIFF step=<n> pc=0x<8> insn=<instruction>
<name> DIFF step=0 (after the start)
<name> DIFF at the end (memory)
  <field> <E₁>=0x<hex> <E₂>=0x<hex>
  mem[0x<8>] <E₁>=0x<2> <E₂>=0x<2>
```

- `<counter>` is `E₁`'s first counter, when it has counters (`fast=` for `fast`). `lift_lockstep`
  has none.
- `<instruction>` is the fetched word (`0x<8>`), a half-word (`0x<4> (16-bit)`) or
  `(fetch fault at 0x<8>)`.
- `<E₁>` and `<E₂>` are the engines' names; `lift_lockstep` uses `sail` and `arch`.
- `<field>` is a field of the reference state: `pc`, `nextPC`, `x0`..`x31`, `priv`, a CSR's name,
  `minstret_increment`, `htif_*`, `insnCnt` (the tick count). `lift_lockstep` names the privilege
  `cur_privilege`, as Sail does, and adds Sail's registers that `RV32_Arch_Model` takes as constants.
- `lift_lockstep` also prints `<name> ERROR …` when Sail's model fails.

A driver's summary line is `PASS <driver>_<mode>: …` or `FAIL <driver>_<mode>: …`.

## 6. Checkpoints

`save?` and `restore?` are part of the interface; the contract's `ckpt` field says what they must
do: a restored checkpoint has `Inv` and stands for the state that was saved.

**RISC-V route 1: `lift-ckpt v1`** (milestone M6; `LIFTRV32Sail/Fast_Engine/Ckpt.lean`). The six knob
engines share `Fast_Engine`'s state `M` (their decode caches live inside one `run`), so they share one
format: `save?` is `Fast_Engine.Ckpt.save` and `restore?` is `Fast_Engine.Ckpt.restore` on each, and a
checkpoint written by one engine resumes on any other. `arch` has none (both `none`): the image below its
page table is a function, which cannot be listed.

The file, every number unsigned and little-endian:

| field | bytes |
|---|---|
| the line `lift-ckpt v1` | 13 (with its newline) |
| `pc` | 4 |
| the number of register entries (33), then each entry: x0..x31, then `RV32_Arch_Model`'s stored `x 0` | 4, then 4 each |
| `minstret`, `mcycle`, `mtime` | 8 each |
| `mip` | 4 |
| Sail's `minstret_increment`, the driver's tick count (one step since the last tick) | 1 each (0 or 1) |
| `mstatus` | 8 |
| `misa`, `mie`, `mtvec`, `mscratch`, `mepc`, `mcause`, `mtval`, `mcountinhibit` | 4 each |
| `mtimecmp` | 8 |
| `tselect` | 4 |
| the privilege | 1 (0 User, 1 Supervisor, 3 Machine) |
| HTIF's `tohost` address: 0 (none), or 1 and the address | 1, then 8 |
| HTIF's `tohost`, `done`, `exit_code`, `cmd_write`, `payload_writes` | 8, 1, 8, 1, 1 |
| the number of pages written, then each page: its index (its address / 4096) and its 4096 bytes, by increasing index | 4, then 4 + 4096 each |
| the line `end` | 4 (with its newline) |

- A page never written reads as zeros and is not stored. The HTIF window's bounds are not stored:
  `restore` computes them from the `tohost` address, as the loader does.
- `restore` refuses (`.error`, with a message starting `lift-ckpt:`) a file that does not start with
  the first line, a truncated file, bytes after the last line, a register count other than 33, an x0
  entry that is not 0, a privilege, flag or boolean byte out of range, and a page index at or past 2^20.
  There is no digest.

**Proved** (`LIFTRV32Sail/Fast_Arch_Proof/Ckpt.lean`, gate in `LIFTRV32Sail/Audit.lean`): `restore_save`, for
every state with `Fast_Engine`'s invariant, `restore (save m) = .ok m`: the exact state, so a resumed run
is the run that was saved, on every knob engine. `ckpt_fast_state` gives the contract's `ckpt` field of
the six knob engines (`fastEngine_sound`, `generatedEngine_sound`, `cacheDispatchEngine_sound`,
`blockDispatchEngine_sound`). Not proved: reading and writing the file (`IO.FS`), and what `restore` does
with bytes `save` did not write (it refuses them, or returns a state; its checks are meant to give
that state the invariant, but this is not proved).

**Use.** `lift_run <elf> engine:<e> max:N ckpt-out:<file>` stops after `N` steps and saves;
`lift_run <elf> engine:<e'> ckpt-in:<file>` goes on from the checkpoint (the ELF is still read; `steps=`
counts this run's steps, `minstret=` the state's). `engine_lockstep <A> <B> ckpt` cuts each self-test and
random program after 1, half and all but one of its steps, saves with `A`, restores and runs on with `B`,
and compares with `A`'s whole run (quick tier); `engine_riscv_tests.sh` cuts every riscv-tests program at
half its steps on `fast+block` and resumes on `generated` (full tier).

## 7. How to add an engine (RISC-V route 1)

**A new instruction code or dispatch (G4).** A new instruction code is a constructor of `CodeKnob` and its
arms in continuation style (`Instruction_Code/`), with its contract (`Contract code`) proved once: every
dispatch then gives its engine, with the engine contract by instantiation. A new dispatch is stated
over any code with the contract and proved once. Either way, extend `knobEngine` and `engines` with
literal codes (each engine's loop is specialized for its code) and the knob words in `Engine_Knobs.lean`.

For any other engine:

1. Write the engine: an `IsaEngine RefState σ` value in `LIFTRV32Sail/Engine*.lean`. Either give it
   a step and use `IsaEngine.ofStep`, or write its own loop as `fast` does.
2. Add it to `engines`, so `selectEngine` and `lift_run engine:<name>` find it.
3. Prove its contract, `E.SoundWith archRef Inv`, in `EngineSound.lean` or a module beside it:
   - with `ofStep`: `IsaEngine.ofStep_sound`, from a step lemma `(step s).map view = RV32_Arch_Model.driverStep …`;
   - with a loop of its own: the loop equals `runByStep` on its step (as `Fast_Engine.runN_eq_runByStep`),
     then `runByStep_view`.
   Gate it with an `#audit_axioms` line in `LIFTRV32Sail/Audit.lean`. Extend `selectEngine_sound`.
4. Its Sail theorem is `engine_eq_sail_on_classI E h`. Add its instance and a gate line in
   `Sail_Bridge/FastSail.lean` and `Sail_Bridge/Audit.lean`.
5. Test it: `engine_lockstep <new> arch selftest|control|random|runs|smc`, and on riscv-tests; add it to
   `tests/engine_lockstep_test.sh` (quick tier) and `tests/engine_riscv_tests.sh` (full tier).
6. Add its rows to the route README's "What is proved, and what is not", in the same commit.
